/*******************************************************************************
  User Configuration Header

  File Name:
    user.h

  Summary:
    Build-time configuration header for the user defined by this project.

  Description:
    An MPLAB Project may have multiple configurations.  This file defines the
    build-time options for a single configuration.

  Remarks:
    It only provides macro definitions for build-time configuration options

*******************************************************************************/

#ifndef USER_H
#define USER_H

#include <stddef.h>

// DOM-IGNORE-BEGIN
#ifdef __cplusplus  // Provide C++ Compatibility

extern "C" {

#endif
// DOM-IGNORE-END

// *****************************************************************************
// *****************************************************************************
// Section: User Configuration macros
// *****************************************************************************
// *****************************************************************************

#define USE_LCD_UI
#define FLASH_MOUNT_NAME SYS_FS_MEDIA_IDX2_MOUNT_NAME_VOLUME_IDX0
// See stream_list.h
#define STREAM_LIST_PATH FLASH_MOUNT_NAME "/radio.txt"
#define STREAM_LIST_IMPORT_PATH "/mnt/myDrive0/radio.txt"
// See settings/settings.h
#define CONFIG_PATH FLASH_MOUNT_NAME "/config.json"
#define CONFIG_IMPORT_PATH "/mnt/myDrive0/config.json"

// Task-safe malloc/calloc/free (see common.c). configuration.h must use them for
// TCPIP_HTTP_NET_MALLOC_FUNC/FREE_FUNC and TCPIP_STACK_MALLOC/CALLOC/FREE_FUNC:
// the C library heap has no locking of its own and is shared by all tasks.
void* safe_malloc(size_t size);
void* safe_calloc(size_t nmemb, size_t size);
void safe_free(void* ptr);
// Diagnostics: size of the largest block that can be allocated now (1 KB resolution)
size_t heap_largest_free_block(void);

//DOM-IGNORE-BEGIN
#ifdef __cplusplus
}
#endif
//DOM-IGNORE-END

#endif // USER_H
/*******************************************************************************
 End of File
*/
