# KDE Connect: what works, what doesn't, and what's next

Verified against this machine (`kdeconnectd` running, phone `CPH2569`
paired and reachable, `org.mpris.MediaPlayer2.lollypop` live on the
session bus).

## Reality check (supersedes earlier assumptions)

KDE Connect has **no audio-streaming plugin**. The daemon on this
machine advertises 27 plugins (`kdeconnect_mpriscontrol`,
`kdeconnect_mprisremote`, `kdeconnect_systemvolume`, share, clipboard,
SMS, …) — none of them is audio, and no `kdeconnect_*` PulseAudio/
PipeWire sink appears in `pactl list sinks`. There is no "Send audio to
device" action and no "Play on phone" audio output to select.

What KDE Connect media plugins actually do:

| Plugin | Effect |
| --- | --- |
| `mprisremote` (on phone) | Phone remote-controls **this app's** MPRIS player |
| `mpriscontrol` (on laptop) | This machine remote-controls the **phone's** player |
| `systemvolume` | Volume sync between the two players |

Audio always plays on the device running the player. Media control is
bidirectional; audio transport is not a KDE Connect feature.

## Implemented in Lollypop C++

- `KdeConnectManager` (`backend/`) — GIO D-Bus client of
  `org.kde.kdeconnect`: enumerates paired devices (`devices(bb)`),
  reads `name`/`type`/`isPaired`/`isReachable`, checks
  `mpriscontrol`/`mprisremote` plugin presence, and follows
  `deviceListChanged` / `deviceAdded` / `deviceRemoved` /
  `deviceVisibilityChanged` signals.
- Phone button in the bottom bar (`BottomPlayback`): greyed out with
  no paired device; popover shows device name + reachability, what
  each side can control, and working **Ping** / **Ring phone** actions
  (`ping.sendPing`, `findmyphone.ring`).
- Phone → Lollypop control needs no new code: it already flows through
  `org.mpris.MediaPlayer2.lollypop` (play/pause/next/prev/volume/seek
  from the phone's KDE Connect media notification).

## Success criteria

| Check | Expected |
| --- | --- |
| `kdeconnect-cli --list-devices` | Phone shown paired + reachable |
| Bottom-bar phone button | Enabled, tooltip shows phone name |
| Popover | "reachable", both control-capability lines present |
| Ping button | Phone vibrates / shows ping |
| Ring phone button | Phone rings |
| Phone KDE Connect media notification | Controls Lollypop play/pause/next/volume |
| Pause Lollypop → phone notification | Shows paused state |
| Wi-Fi drop/reconnect | Button tooltip flips offline/online without restart |

Known non-goals: queue/up-next list on the phone (MPRIS has no queue
interface and KDE Connect does not expose one), seek from the phone
notification beyond what the Android client offers.

## Phase 2 (real audio streaming — separate transport)

KDE Connect cannot carry the audio. The laptop-side half that fits
this codebase:

1. `AudioEngine::set_output_device(sink_name)` — set the live
   `pulsesink` `device` property (verified writable via
   `gst-inspect-1.0 pulsesink`) and apply it to rebuilt pipelines;
   persist the choice. This also enables generic HDMI/USB-DAC output
   selection.
2. A named virtual sink to aim at: Snapcast (`snapserver` +
   `module-null-sink`), a PipeWire loopback for WebRTC, or any
   PulseAudio sink. The phone-side client (Snapcast app / Snapweb,
   browser WebRTC) is then the only phone component needed.
3. Phone → laptop audio: `scrcpy --audio` (Android) or a Snapcast/
   WebRTC client on the phone sending to a laptop sink.

## Phase 2 status: output routing implemented

`AudioEngine::set_output_device()` now routes the live `pulsesink` to
any named sink (Settings → Audio output; persisted as
`player.output_device`; mid-track switches rebuild the pipeline at the
same position). Sink list comes from `pactl list sinks`.

To stream to the phone today with Snapcast:

```bash
sudo apt install snapserver   # laptop side
pactl load-module module-null-sink sink_name=snapcast \
    sink_properties=device.description=Snapcast
# point snapserver's pipewire/pulse source at the snapcast sink's monitor,
# then in Lollypop: Settings -> Audio output -> Snapcast
# phone: Snapcast app (F-Droid) or Snapweb in the browser -> this machine
```

Exact `snapserver.conf` source syntax varies by version; the sink name
above is the contract Lollypop needs. Generic sinks (HDMI, USB DAC)
work the same way. Phone → laptop audio remains `scrcpy --audio`
(Android) — no laptop-side code needed.
