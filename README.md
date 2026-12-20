# esphome-wiim-events

ESPHome external component that subscribes to a WiiM's UPnP events and fires when the volume or mute state changes, no matter where the change came from (AirPlay, the WiiM app, another controller).

I wrote it for an ESP32 IR bridge in front of my WiiM Pro, so an LED can react to volume changes made over AirPlay.

## Usage

```yaml
external_components:
  - source: github://DidierGuyaux/esphome-wiim-events@main
    components: [wiim_events]

wiim_events:
  host: 192.168.0.157   # IP address of the WiiM
  on_volume_change:
    - logger.log:
        format: "Volume: %d"
        args: [x]
  on_mute_change:
    - logger.log:
        format: "Muted: %d"
        args: [x]
```

Optional settings and their defaults:

```yaml
  port: 49152
  event_path: /upnp/event/rendercontrol1
  callback_port: 8099
  subscription_timeout: 300s
```

The subscription is refreshed before it expires (renewals return 412 on some WiiM firmware, so it subscribes again instead). ESP-IDF framework only.
