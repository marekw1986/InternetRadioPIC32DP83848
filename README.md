# InternetRadioPIC32DP83848

## Drives

| Drive | Mounted as | LCD menu | WebUI |
|---|---|---|---|
| SD card | `/mnt/myDrive0` | SD | `1:` |
| USB drive | `/mnt/myDrive1` | USB (`music` directory) | `2:` |
| SPI flash SST25VF016B (2 MB) or SST25VF032B (4 MB) | `/mnt/myDrive2` | - | - |

The SPI flash has to be formatted once with the `flashformat` console command, which erases all its content.
`flashcopy <path>` copies a file to it, e.g. `flashcopy /mnt/myDrive1/music/bell.mp3`. The path can't contain spaces.

## Stations

`radio.txt` has one station per line. Names should be unique:

```
Station name : http://address/path
Another station : http://address:8000/path
```

The list is kept in the main directory of the SPI flash. To set or change it, save `radio.txt` in the main directory of
the SD card and restart the radio, in the same way as for `config.json` (see [Configuration](#configuration)). The radio
restarts only once if both files are new.

A list with a wrong line is ignored as a whole and the one on the flash stays in use; the number of the line is printed
on the serial console. Empty lines are allowed only at the end and a line can have up to 510 characters. `https://`
addresses are accepted, but can't be played.

`radio.txt` on the USB drive isn't used. It can be copied once with `flashcopy /mnt/myDrive1/radio.txt`, without
checking; restart the radio then.

## Configuration

Settings are kept in `config.json` in the main directory of the SPI flash. To set or change them:

1. Format the SPI flash with the `flashformat` console command, if it hasn't been done yet.
2. Save `config.json` in the main directory of the SD card.
3. Insert the card and restart the radio. The file is checked and copied to the flash, and the
   radio restarts once more to use it. Then the card can be removed.

```json
{
  "network": {
    "dhcp": false,
    "ip": "192.168.1.50",
    "netmask": "255.255.255.0",
    "gateway": "192.168.1.1",
    "dns": ["192.168.1.1", "8.8.8.8"]
  },
  "ntp": "pool.ntp.org",
  "timezone": 1,
  "dst": true,
  "mqtt": {
    "host": "192.168.1.10",
    "port": 1883,
    "user": "radio",
    "password": "secret",
    "prefix": "home/livingroom"
  }
}
```

Everything can be omitted, then the default value is used:

| Option | Default | Notes |
|---|---|---|
| `network.dhcp` | `true` | Addresses below are used only when it is `false` |
| `network.ip` | `192.168.1.77` | |
| `network.netmask` | `255.255.255.0` | |
| `network.gateway` | `192.168.1.1` | Must be in the same network as `ip`; `0.0.0.0` if there is none |
| `network.dns` | the gateway | One address or a list of up to two |
| `ntp` | `pool.ntp.org` | Up to 63 characters |
| `timezone` | `1` | Hours from UTC in winter, e.g. `-5` or `5.5` |
| `dst` | `true` | Add an hour in summer, by the European Union rules (last Sunday of March to last Sunday of October) |
| `mqtt` | none | Without this section MQTT is disabled |
| `mqtt.host` | none | Required in the `mqtt` section |
| `mqtt.port` | `1883` | |
| `mqtt.user`, `mqtt.password` | none | Omit them if the broker doesn't require login |
| `mqtt.prefix` | `etherplayer` | Beginning of MQTT topics, see [Home Assistant](#home-assistant-mqtt) |

A file on the SD card with any wrong value is ignored as a whole and the settings from the flash stay in use; the reason
is printed on the serial console. A correct file on the card always replaces the one on the flash at startup, so remove
the card if you want to change the file on the flash with `flashcopy`. The file can have up to 2048 bytes.

The radio doesn't wait for the SD card. A card inserted later than about 10 seconds after start isn't checked until the
next start.

Console commands: `config` shows the settings in use, `configreset` removes the file from the flash. The WebUI only shows
the network settings.

## Home Assistant (MQTT)

Add the `mqtt` section to `config.json` (see [Configuration](#configuration)). `host` is an IP address or a name known
to the DNS server, `.local` names are not supported.

Home Assistant discovers the "Internet Radio" device on its own (MQTT integration, default
`homeassistant` discovery prefix).

Topics of the radio are `<prefix>/<device id>/...`, where the device id is `ep_` and the MAC address, e.g.
`home/livingroom/ep_aabbccddeeff/state`. Set `mqtt.prefix` to group devices, for example by location. It can have up to
48 ASCII characters, without `+`, `#`, `"`, `\` and without `$` at the beginning; slashes around it are removed. The
prefix doesn't change the discovery topics or the entities in Home Assistant. After changing it, the old retained
`status` and `state` messages stay on the broker until they are deleted there.

Station names come from `radio.txt` (see [Stations](#stations)) and should be unique. The list in Home Assistant is updated when the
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
Send its address to `<prefix>/<device id>/cmd/announce`, or as a message to the "Announcement" notify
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
