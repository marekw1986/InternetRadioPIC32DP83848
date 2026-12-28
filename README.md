# InternetRadioPIC32DP83848

## Drives

| Drive | Mounted as | LCD menu | WebUI |
|---|---|---|---|
| SD card | `/mnt/myDrive0` | SD | `1:` |
| USB drive | `/mnt/myDrive1` | USB (`music` directory) | `2:` |
| SPI flash SST25VF016B (2 MB) | `/mnt/myDrive2` | - | - |

The SPI flash has to be formatted once with the `flashformat` console command, which erases all its content.
`flashcopy <path>` copies a file to it, e.g. `flashcopy /mnt/myDrive1/music/bell.mp3`. The path can't contain spaces.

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

### FM and AM radio

FM can be tuned from 64 to 108 MHz. Seeking covers 87.5-108 MHz, or 64-108 MHz when it starts below 87.5 MHz.
The Si4732 can't receive anything above 108 MHz, so the airband and the 2 m amateur band aren't available.

AM covers 153 kHz to 30 MHz. The antenna is connected to X2 of the tuner board: a ferrite or loop antenna for long
and medium wave, a few metres of wire for short wave. Seeking works in the band that is on: long wave, medium wave
(9 kHz channels) or one of the short wave broadcast bands. AM can be started only from Home Assistant or with the
`amtune` console command, there is no menu item on the LCD.

Console commands `amscan` and `amtune <kHz>` help to check long and medium wave reception and to set the antenna.

### SSB

"AM mode" in Home Assistant selects AM, LSB or USB. SSB is tuned with "AM frequency" in 10 Hz steps; the seek buttons
change the frequency by 100 Hz. Amateurs use LSB below 10 MHz and USB above.

The Si4732-A10 and Si4735-D60 need a patch for SSB, loaded each time SSB is turned on, which takes a few seconds.
It is compiled into the firmware from `firmware/src/radio/patch_full.h`, which comes from the
[SI4735 Arduino library](https://github.com/pu2clr/SI4735). The patch was published by Vadim Afonkin.

### Announcements

The radio can interrupt what it is playing, play an audio file (e.g. text to speech) once and go back.
Send its address to `etherplayer/<device id>/cmd/announce`, or as a message to the "Announcement" notify
entity. The address can be preceded by volume (1-100), used only for the announcement:

```
80 http://192.168.1.10:8123/local/doorbell.mp3
```

Only `http://` is supported, up to 255 characters. Streams and radio are started again afterwards, MP3 and AAC files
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
