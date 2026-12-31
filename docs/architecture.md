# Architecture

`PulseIt.exe` supervises the native link, standalone radio bridge, Python HTTPS receiver/sender and BLE helper. Helpers belong to a session and are drained or stopped when it ends. Readiness reports the failing startup stage and helper exit instead of a generic timeout.

`awdl_link.exe` links GPL-3.0-or-later OWL. It drives synchronization, peers, scheduled frames and a TAP-Windows6 interface (`awdl0`), or optionally a Wintun one (`awdl1`). `devourer-bridge.exe` is a separate GPL-2.0-only executable owning USB, RX, injection, channel and hardware ACK identity. They exchange bounded messages over a local single-client named pipe. The shared protocol and frame filter are MIT licensed; neither build links the other project's objects.

Joining received packets is experimental and off by default. Windows acknowledges about every second TCP packet, and each acknowledgement costs airtime. With `--wintun`, the link holds consecutive segments of one connection for at most about 3 ms and hands Windows one larger packet. TAP-Windows6 is Layer 2 with a fixed MTU, so this needs Wintun, which is Layer 3: the link adds and removes the Ethernet header itself. On December 30–31, 2026, receives of 90–112 MB files averaged 25.6 MB/s with up to 16 segments per packet (12 runs, 23.6–27.6) and 22.5 MB/s without joining (17 runs, 17.3–24.8). The gain varied between rounds, from 5% to 19% in the two closest comparisons, on one phone and one PC.

The Python service handles discovery, approval and uploads over HTTPS on the AWDL link-local interface. It uses bounded disk-backed streaming, validates archives and approved metadata, and publishes a completed transfer folder only after validation. An OS-held folder lease prevents competing receivers sharing a destination. Only explicit matching approval accepts a transfer; silence declines.

Discovery distinguishes radio sightings from verified HTTPS endpoints. Sending revalidates stale endpoints without silently substituting another device with the same name. Approval and uploads are not automatically replayed after ambiguous failure.

Windows BLE advertising is shared and can be blocked. Ordinary retries do not reset Bluetooth. Explicit recovery may pause connected-device services and cycle Bluetooth, then attempts to restore services. Publisher status does not prove the iPhone heard an advertisement.

Logs contain UTC/monotonic timing, HTTP phases and radio/queue counters. Diagnostic export excludes private keys and received contents, but names, addresses, file names and paths can remain. Treat exports and captures as private.
