#include <stdlib.h>
#include <stdint.h>
#include <ctype.h>

#include "http_header_parser.h"
#include "vs1053/mediainfo.h"
#include "FreeRTOS.h"

#define WORKING_BUFFER_SIZE 512
static char* working_buffer = NULL;
static uint16_t http_code = 0;
static http_err_t error_code = HTTP_ERR_UNKNOWN;

static int32_t content_length = -1;
static size_t body_len = 0;        //Bytes after the headers in the last received data
static bool skip_line = false;     //Rest of a line longer than the buffer is ignored

static void analyze_line(char* line, uri_t* uri);
static void analyze_icy_name(char* value);
static http_res_t parse_line(uri_t* uri);
static http_res_t http_finalize_parsing(uri_t* uri);

bool http_prepare_parser(void) {
    http_release_parser();  //Previous connection may have been lost before the end of headers
    http_code = 0;
    skip_line = false;
    content_length = -1;
    body_len = 0;
    error_code = HTTP_ERR_UNKNOWN;
    working_buffer = (char*)pvPortMalloc(WORKING_BUFFER_SIZE*sizeof(char));
    if (working_buffer == NULL) {
        error_code = HTTP_ERR_ALOC;
        return false;
    }
    memset(working_buffer, 0x00, WORKING_BUFFER_SIZE);
    return true;
}

void http_release_parser(void) {
    if (working_buffer) {
        vPortFree(working_buffer);
        working_buffer = NULL;
        http_code = 0;
        error_code = HTTP_ERR_UNKNOWN;
    }
}

http_err_t http_get_err_code(void) {
    return error_code;
}

int32_t http_get_content_length(void) {
    return content_length;
}

size_t http_get_body_len(void) {
    return body_len;
}

static http_res_t http_finalize_parsing(uri_t* uri) {
    switch(http_code) {
        case 200:
        error_code = HTTP_NO_ERR;
        return HTTP_HEADER_OK;
        break;
        
        case 301:
        case 302:
        if ( (strlen(uri->server) == 0) || (strlen(uri->file) == 0) || (uri->port == 0) ) {
            error_code = HTTP_ERR_NO_DATA;
            return HTTP_HEADER_ERROR;
        }
        error_code = HTTP_NO_ERR;
        return HTTP_HEADER_REDIRECTED;
        break;
        
        default:
        error_code = HTTP_ERR_UNKNOWN;
        return HTTP_HEADER_ERROR;
        break;
    }
    
    return HTTP_HEADER_ERROR;
}

//Header names are case insensitive (there is no strcasecmp in XC32)
static bool is_header(const char* line, const char* name) {
    while (*line && tolower((unsigned char)*line) == tolower((unsigned char)*name)) {
        line++;
        name++;
    }
    return (*line == '\0') && (*name == '\0');
}

static void analyze_line(char* line, uri_t* uri) {
    char* value = strchr(line, ':');
    if (value == NULL) { return; }    //Delimiter not found
    *value = '\0';
    value++;
    while (*value == ' ' || *value == '\t') { value++; }    //Space after colon is optional
    if (is_header(line, "Location")) {
        parse_url(value, strlen(value), uri);
    }
    else if (is_header(line, "Content-Length")) {
        content_length = (*value >= '0' && *value <= '9') ? strtol(value, NULL, 10) : -1;
    }
    else if (is_header(line, "icy-name")) {
        analyze_icy_name(value);
    }
}

static void analyze_icy_name(char* value) {
    if (*value == '\0') { return; }    //Keep the name from the stream list
    for (char* c = value; *c; c++) {
        //The title is put into JSON by web UI
        if (*c == '"') { *c = '\''; }
        else if (*c == '\\') { *c = '/'; }
        else if ((unsigned char)*c < 0x20) { *c = ' '; }
    }
    mediainfo_title_set(value);
}

//Parses single, null terminated line stored in working_buffer
static http_res_t parse_line(uri_t* uri) {
    if (working_buffer[0] == '\0') {
        return http_finalize_parsing(uri);
    }
    if (http_code != 0) {
        //First line already parsed, parsing next lines
        analyze_line(working_buffer, uri);
        return HTTP_HEADER_IN_PROGRESS;
    }
    //First line is not parsed
    if ( (strncmp(working_buffer, "HTTP/", 5) == 0) || (strncmp(working_buffer, "ICY", 3) == 0) ) {
        char* tok = strchr(working_buffer, ' ');
        if (tok != NULL) { http_code = atoi(tok+1); }
        if (http_code == 0) {
            error_code = HTTP_ERR_PARSING_CODE;
            return HTTP_HEADER_ERROR;
        }
        //Now we begin parsing parameters, so clean uri
        memset(uri, 0x00, sizeof(uri_t));
    }
    return HTTP_HEADER_IN_PROGRESS;
}

http_res_t http_parse_headers(char* str, size_t len, uri_t* uri) {
    if (working_buffer == NULL) {
        error_code = HTTP_ERR_ALOC;
        return HTTP_HEADER_ERROR;
    }
    if (str == NULL) {
        error_code = HTTP_ERR_STR_NULL;
        return HTTP_HEADER_ERROR;
    }
    
    while (len > 0) {
        //Append as much as fits, the rest is added in the next iteration
        size_t used = strlen(working_buffer);
        size_t chunk = WORKING_BUFFER_SIZE - used - 1;
        if (chunk > len) { chunk = len; }
        memcpy(working_buffer + used, str, chunk);
        working_buffer[used + chunk] = '\0';
        str += chunk;
        len -= chunk;
        size_t filled = used + chunk;   //The body is binary, so strlen() can't be used for it
        
        //Received data may contain many lines, so parse all complete ones
        char* line_end;
        while ( (line_end = strstr(working_buffer, "\r\n")) != NULL ) {
            *line_end = '\0';
            if (skip_line) {
                skip_line = false;
            }
            else {
                http_res_t result = parse_line(uri);
                if (result != HTTP_HEADER_IN_PROGRESS) {
                    body_len = filled - (line_end + 2 - working_buffer) + len;
                    return result;
                }
            }
            //Source and destination overlap, so memmove is necessary
            char* next_line = line_end + 2;
            filled -= next_line - working_buffer;
            memmove(working_buffer, next_line, strlen(next_line) + 1);
        }
        
        used = strlen(working_buffer);
        if (used == WORKING_BUFFER_SIZE - 1) {
            //Line doesn't fit in the buffer. Ignore it, but keep the last
            //character, as it may be the first half of \r\n
            skip_line = true;
            working_buffer[0] = working_buffer[used - 1];
            working_buffer[1] = '\0';
        }
    }
    
    return HTTP_HEADER_IN_PROGRESS;
}

uint8_t parse_url (const char* url, size_t len, uri_t* uri) {
	const char* tok;
    const char* serverbegin = url;
	const char* rest;
	const char* port;
	size_t serverlen = 0;
    size_t filelen = 0;
    
	if (uri == NULL) return 0;
	
	tok = strstr(url, "://");
	if (tok) {
		if (tok >= url+len) return 0;
		if (strncmp(url, "https", 5) == 0) {    //HTTPS
			uri->https = 1;
			uri->port = 443;
		}
		else if (strncmp(url, "http", 4) == 0) {    //plain old HTTP
			uri->https = 0;
			uri->port = 80;
		}
		else {
			//It is different protocol
			return 0;
		}
		rest = tok+3;
        serverbegin = rest;
		if (rest >= url+len) return 0;
	}
	else {
		//printf("No protocol specified - assuming HTTP\r\n");
		uri->https = 0;
		uri->port = 80;
	}
	
	//printf("%s\r\n", url);
	
	tok = strchr(serverbegin, ':');
	rest = strchr(serverbegin, '/');
	if (tok && rest && tok > rest) { tok = NULL; }	//Colon in the path isn't a port
	if (tok) {
		if (tok >= url+len) return 0;
        serverlen = tok-serverbegin;
		rest = tok+1;
		if (rest >= url+len) return 0;
		//printf("Wykryto dwukropek: %s\r\n", rest);
		tok = strchr(rest, '/');
		if (tok) {
			if (tok >= url+len) return 0;
			//printf("Wykryto znak /, wszystko ok. %s\r\n", tok);
			port = rest;
            size_t portlen = tok-port;
            if (portlen > 5) {
                return 0;
            }
            char tmp[6];
            memcpy((char*)tmp, (const char*)port, portlen);
            tmp[portlen] = '\0';
			uri->port = atoi(tmp);
			if (uri->port == 0) {
				//printf("Nieprawid?owy port %d\r\n", uri->port);
				return 0;
			}
			rest = tok;
		}
		else {
			//printf("Oczekiwano znaku /, cos jest nie tak\r\n");
			return 0;
		}
	}
	else {
		//printf("Nie wykryto dwukropka\r\n");
		tok = strchr(serverbegin, '/');
		if (tok) {
			if (tok >= url+len) { return 0; }
            serverlen = tok-serverbegin;
			rest = tok;
			if (rest >= url+len) { return 0; }
		}
		else {
			//printf("Oczekiwano znaku /, cos jest nie tak\r\n");
			return 0;
		}
	}
    
    if (serverlen >= sizeof(uri->server)) { return 0; }
	memcpy(uri->server, serverbegin, serverlen);
    uri->server[serverlen] = '\0';
	filelen = strlen(rest);
    if (filelen >= sizeof(uri->file)) { return 0; }
	memcpy(uri->file, rest, filelen);
    uri->file[filelen] = '\0';
	return 1;
}
