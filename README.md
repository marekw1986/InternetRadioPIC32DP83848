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

TLS is not supported, so keep the broker in the local network and
create a separate account for the radio.
