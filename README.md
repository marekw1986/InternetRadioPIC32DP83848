# InternetRadioPIC32DP83848

## Home Assistant (MQTT)

Create `mqtt.txt` in the root directory of the USB drive (next to `radio.txt`) and restart the radio:

```
host=192.168.1.10
port=1883
user=radio
password=secret
```

`port` defaults to 1883; `user` and `password` can be omitted. Use an IP address or a name known to
the DNS server, `.local` names are not supported. Without this file MQTT is disabled.

Home Assistant discovers the "Internet Radio" device on its own (MQTT integration, default
`homeassistant` discovery prefix).

Station names come from `radio.txt` and should be unique. The list in Home Assistant is updated when the
radio connects to the broker, so restart the radio after changing the file.

### Announcements

The radio can interrupt what it is playing, play an audio file (e.g. text to speech) once and go back.
Send its address to `etherplayer/<device id>/cmd/announce`, or as a message to the "Announcement" notify
entity. The address can be preceded by volume (1-100), used only for the announcement:

```
80 http://192.168.1.10:8123/local/doorbell.mp3
```

Only `http://` is supported, up to 255 characters. Streams and FM radio are started again afterwards, MP3 and AAC files
continue from the same place, other files start from the beginning.

To speak a text, add this to `configuration.yaml` (the token is created in the Home Assistant user
profile, Security tab; change the address and the text to speech engine to yours):

```yaml
rest_command:
  tts_get_url:
    url: http://192.168.1.10:8123/api/tts_get_url
    method: post
    content_type: application/json
    headers:
      authorization: !secret radio_tts_token   # "Bearer <token>"
    payload: '{{ {"engine_id": engine, "message": message} | to_json }}'

script:
  radio_say:
    fields:
      message:
        required: true
    sequence:
      - action: rest_command.tts_get_url
        data:
          engine: tts.google_translate_en_com
          message: "{{ message }}"
        response_variable: tts
      - action: notify.send_message
        target:
          entity_id: notify.internet_radio_announcement
        data:
          message: "80 http://192.168.1.10:8123{{ tts.content.path }}"
```

Then call `script.radio_say` with a `message`.

TLS is not supported, so keep the broker in the local network and
create a separate account for the radio.
