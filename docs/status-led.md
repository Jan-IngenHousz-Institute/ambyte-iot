# Status LED

The firmware owns the RGB LED; schedules do not drive it. It gives one short
flash per cycle. The colour is the first state that applies:

| Colour | Meaning |
| --- | --- |
| red | SD card not mounted |
| red, double flash | on battery below 3.5 V (see the power note below) |
| purple | not provisioned |
| green | schedule running, AWS accepted a publish in the last 15 minutes |
| blue | schedule running, nothing accepted by AWS in the last 15 minutes |
| white | idle (schedule finished or not started), delivery confirmed |
| yellow | idle, nothing accepted |

**Power note.** The blinker is written to flash every 3 s at full brightness on
external power and every 15 s at 1/8 brightness on battery, with the red double
flash for a low battery. Its external-power probe is
`device_commands_publish_power_ok()`, which has always returned true since
publishing was kept on during battery operation (2026-11-13). In current
firmware the LED therefore flashes every 3 s at full brightness on battery too,
and the low-battery double flash does not appear. This predates the delivery
change below and is tracked separately.

## Delivered, not connected

Until December 2026 green and white meant only that Wi-Fi was associated. In
the AIKO D3 deployment the units joined a network with no internet and showed
green for three days while nothing reached AWS.

Green and white now need a PUBACK that AWS accepted within the last 15 minutes,
for any QoS 1 publish: queued measurements and the stored telemetry heartbeat
(every 300 s by default), the direct telemetry heartbeat (every 15 min) and
command replies. A refused PUBACK (reason code 0x80 or higher) does not count,
and nothing counts before the first acceptance after boot.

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

`status` on the CLI prints the delivery state on its own. The LED can still
show a higher-priority colour, such as red for a missing SD card:

```text
 - Delivery: confirmed, accepted PUBACK within 15 min
 - Delivery: not confirmed in the last 15 min
```
