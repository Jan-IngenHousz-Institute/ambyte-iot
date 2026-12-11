# Status LED

The firmware owns the RGB LED; schedules do not drive it. It gives one short
flash per cycle: every 3 s at full brightness on external power, every 15 s at
1/8 brightness on battery. The colour is the first state that applies:

| Colour | Meaning |
| --- | --- |
| red | SD card not mounted (always 3 s, full brightness) |
| red, double flash | on battery below 3.5 V |
| purple | not provisioned |
| green | schedule running, AWS accepted a publish in the last 15 minutes |
| blue | schedule running, nothing confirmed by AWS in the last 15 minutes |
| white | idle (schedule finished or not started), delivery confirmed |
| yellow | idle, nothing confirmed |

## Delivered, not connected

Until December 2026 green and white meant only that Wi-Fi was associated. In
the AIKO D3 deployment the units joined a network with no internet and showed
green for three days while nothing reached AWS.

Green and white now need a PUBACK that AWS accepted within the last 15 minutes.
That window holds three default heartbeats (300 s), so one lost acknowledgement
does not make the LED flicker. A refused PUBACK (reason code 0x80 or higher) does
not count, and nothing counts before the first acceptance after boot.

```mermaid
stateDiagram-v2
    [*] --> NotConfirmed: boot
    NotConfirmed --> Confirmed: PUBACK accepted
    Confirmed --> Confirmed: PUBACK accepted<br/>(15 min window restarts)
    Confirmed --> NotConfirmed: 15 min without an accepted PUBACK
    note right of Confirmed: green (running) / white (idle)
    note right of NotConfirmed: blue (running) / yellow (idle)
```

The connectivity watchdog is separate. It counts refused acknowledgements as
proof of a working link and is seeded at boot, because it decides whether to
reboot the unit, not what to show.

`status` on the CLI prints the same state:

```text
 - Delivery: confirmed, PUBACK within 15 min (LED green/white)
 - Delivery: not confirmed (LED blue/yellow)
```
