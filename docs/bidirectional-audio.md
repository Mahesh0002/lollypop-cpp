# Bidirectional phone ↔ laptop audio

Two independent one-way transports (no single tool does both):

| Direction | Transport | Laptop piece |
| --- | --- | --- |
| Laptop → phone speakers | Snapcast | `snapserver` (user-local install) + `snapcast` null sink; Lollypop routes via Settings → Audio output |
| Phone → laptop speakers | scrcpy audio forwarding over adb | `scrcpy --no-video` plays captured phone audio on laptop output |

KDE Connect remains the control plane for both (media control,
pairing identity, ping/ring) — see `docs/kde-connect.md`.

## Laptop → phone (Snapcast) — set up on this machine

| Item | Value |
| --- | --- |
| Binaries | `~/.local/opt/snapcast/bin/{snapserver,snapclient}` (Debian trixie debs extracted to `~/.local/opt/snapcast/`, symlinked from `~/.local/bin/`) |
| Config | `~/.config/snapserver/snapserver.conf` (template: `tools/snapcast/snapserver.conf`) |
| Service | `snapserver-lollypop.service` (systemd **user** unit, enabled; template in `tools/snapcast/`) |
| Source | `process:///usr/bin/parec` capturing the `snapcast.monitor` source, 48000:16:2 |
| Sink | `snapcast` (module-null-sink, created by the unit; description "Snapcast") |
| Ports | stream 1704, control 1705, Snapweb HTTP 1780 |

Verified end-to-end with a loopback `snapclient`: stream went
idle→playing when a tone was played into the `snapcast` sink, client
received FLAC 48000:16:2, Snapweb returned HTTP 200.

Use it:

1. In Lollypop: Settings → Audio output → **Snapcast**.
2. On the phone: install the **Snapcast** app (F-Droid/Play Store),
   add server `192.168.29.237` (or open `http://192.168.29.237:1780/`
   Snapweb in the browser and pick this machine), connect.
3. To send audio back to laptop speakers: switch Audio output to
   System default (or the headphones sink).

Notes: Avahi/mDNS is unavailable on this machine, so the phone must
connect by IP, not auto-discovery. The sink exists only while the
user service runs (it is enabled at login).

## Phone → laptop (scrcpy) — needs one phone-side step

Installed user-local: `~/.local/bin/scrcpy` (v5.1 tarball in
`~/.local/opt/scrcpy/`, includes its own `adb`; platform-tools adb also
in `~/.local/bin/adb`). `adb` runs, but the phone is not yet
advertising a wireless-debugging service.

One-time phone setup:

1. Settings → About phone → tap Build number 7× (Developer options).
2. Developer options → **Wireless debugging** on.
3. "Pair device with pairing code" → note the IP:port and code shown.
4. On the laptop: `adb pair 192.168.29.222:<pairing-port>` then type
   the code. After that, `adb mdns services` lists the phone and plain
   `adb devices` shows it on the same Wi-Fi.

Play phone audio on the laptop (audio only, no window):

```bash
scrcpy --no-video --audio-codec=opus --audio-bitrate=128K
```

Anything playing on the phone (music, video, calls media) is captured
by Android's audio capture and played on the laptop's default output.
Screen mirroring is the same command without `--no-video`.

## Success criteria

| Check | Expected |
| --- | --- |
| `systemctl --user status snapserver-lollypop` | active (running), `parec` child present |
| `pactl list short sinks` | `snapcast` sink present |
| Lollypop Settings → Audio output | "Snapcast" selectable; playing moves stream to it (`pactl list short sink-inputs`) |
| Phone Snapcast app / Snapweb → `192.168.29.237` | Client listed in `Server.GetStatus`; stream `playing` while music plays |
| `adb devices` after pairing | Phone listed, no `unauthorized` |
| `scrcpy --no-video ...` | Phone audio audible on laptop speakers; no scrcpy window |
