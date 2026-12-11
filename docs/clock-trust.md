# Clock trust across power loss

In December 2026 the AIKO D3 units lost their clocks after about an hour
without power, even with a charged backup supply. On the restarts that followed,
13 units stamped three days of data between about 2 and 25 hours behind and
reported the clock as trusted (`health.clock.suspect: false`). Two faults
combined.

1. **The RTC never switched to its backup supply.** The PCF2131 resets
   Control_3 PWRMNG[7:5] to `0b111`, which disables battery switch-over. The
   driver never changed it, so the calendar lived only as long as VDD. The bench
   board read `ctrl3=0xe0` before this fix.
2. **A fallback clock became trusted on the next restart.** When a boot fell
   back (RTC calendar invalid, or a calendar behind the persisted high-water
   mark), the firmware marked the clock suspect for that boot only. It then
   wrote the fallback time into the RTC, so the next boot read a valid calendar
   and reported `source rtc, suspect no`.

## RTC switch-over

`PCF2131_base::begin()` now writes PWRMNG `0b000` (standard switch-over with
battery-low detection) on every boot and keeps the other Control_3 bits. The
register itself survives only while VDD or the backup supply holds, so writing
it once at the factory is not enough.

`rtc` on the CLI prints the register:

```text
RTC ctrl3=0x00 pwrmng=0 switchover=standard bf=0 blf=0
```

`switchover=OFF` (`pwrmng=7`) on a unit means it runs firmware without this fix,
or the write failed. `bf` is the battery switch-over flag and `blf` the
battery-low flag.

## The unverified latch

Suspicion now outlives the boot. `clock_trust` keeps a latch in NVS
(`time_trust/unverified`). Any fallback sets it; only SNTP or an explicit
operator set (`rtc set`, MQTT `set_time`) clears it.

```mermaid
stateDiagram-v2
    [*] --> Verified
    Verified --> Unverified: boot with an invalid RTC calendar,<br/>OSF/read disagreement,<br/>or high-water floor adopted
    Unverified --> Unverified: restart<br/>(RTC now reads valid, still suspect)
    Unverified --> Verified: SNTP sync or operator set<br/>(cleared for the next boot)
    Verified --> Verified: restart with a valid RTC
```

A boot that started suspect stays suspect until it restarts, even after SNTP
corrects it: data stamped before the correction is not trustworthy, and
`suspect` describes the boot. The next boot starts clean.

```mermaid
flowchart TD
    A[boot] --> B{RTC calendar valid<br/>and OSF agrees?}
    B -->|no| S[suspect, set latch]
    B -->|yes| C{latch set in NVS?}
    C -->|yes, or unreadable| S2[suspect, source rtc]
    C -->|no| D{clock below<br/>high-water mark?}
    S --> D
    S2 --> D
    D -->|yes| H[adopt floor: source hwm, suspect, set latch]
    D -->|no| R[keep RTC time]
    H --> N{SNTP sync this boot?}
    R --> N
    N -->|yes| V["source sntp, clear latch<br/>(this boot keeps its suspect flag)"]
    N -->|no| K[latch stays for the next boot]
```

The latch is written only on transitions. A failed write keeps the RAM copy
unchanged, so the next boot guard or the next SNTP sync retries it. An
unreadable latch counts as set.

### What a suspect clock changes

- Telemetry reports `health.clock.suspect: true` (see
  [mqtt-payload.md](mqtt-payload.md)).
- Power protection treats the clock as not valid and orders brownouts by boot
  count instead of UTC (see [power-protect.md](power-protect.md)).
- Uploads are not blocked. `sync_runner` needs only a clock past 2024.

A unit whose network blocks NTP keeps reporting suspect after a fallback until
an operator sets the time. That is the intended trade: a guessed clock is not
reported as a known one.

## Checking a unit

```text
ambyte> rtc
RTC ctrl3=0x00 pwrmng=0 switchover=standard bf=0 blf=0
ambyte> status
 - Clock: source sntp, suspect no
```

## Bench validation

Captures are under [images/clock-trust](images/clock-trust/README.md). The
sequence on the bench board:

| Step | Build | Result |
| --- | --- | --- |
| Before the RTC fix | this branch without the PWRMNG write | `ctrl3=0xe0 pwrmng=7 switchover=OFF` |
| After the RTC fix | this branch | `ctrl3=0x00 pwrmng=0 switchover=standard` |
| RTC set ~20 h behind, restart, no NTP | test build with an unreachable NTP server | `CLOCK ROLLBACK ... adopted durable floor`, `source hwm, suspect yes` |
| Restart again, no NTP | same | latch warning, `source rtc, suspect yes` (before the fix: `suspect no`) |
| RTC set behind, restart with NTP | this branch | rollback, then SNTP: `source sntp, suspect yes` |
| Restart | this branch | `source sntp, suspect no`: the latch was cleared |

The host test `tests/test_clock_trust.py` replays the AIKO sequence against a
fake NVS. A physical power-off retention test (VDD removed for over an hour)
has not been run yet: the bench board has a LiPo that keeps VDD up.
