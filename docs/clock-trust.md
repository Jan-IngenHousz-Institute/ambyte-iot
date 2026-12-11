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
2. **A fallback clock became trusted on the next restart.** The firmware marked
   the clock suspect only when it adopted the persisted high-water floor or when
   the RTC's oscillator-stop flag (OSF) disagreed with the calendar read, and
   only for that boot. An invalid calendar filled in from the firmware's build
   time (`flash_time`) was not marked at all. The fallback was then written
   into the RTC, so the next boot read a valid calendar and reported
   `source rtc, suspect no`.

## RTC switch-over

`PCF2131_base::begin()` now writes PWRMNG `0b000` (standard switch-over with
battery-low detection) on every boot. The register itself survives only while
VDD or the backup supply holds, so writing it once at the factory is not
enough. The write keeps the other Control_3 bits, but the existing interrupt
clear in `begin()` resets BF (the switch-over flag) just before it, so the
driver keeps a copy of Control_3 as it read at boot.

`rtc` on the CLI prints the live register and the boot copy, also when the
calendar itself is invalid. For example, after a power-off that the backup
supply bridged:

```text
RTC: 2026-12-11 09:57:10 (1796983030)
RTC ctrl3=0x00 pwrmng=0 switchover=standard bf=0 blf=0
RTC at boot: ctrl3=0x08 bf=1 blf=0
```

The boot line is absent if that first read failed. `switchover=OFF`
(`pwrmng` 6 or 7) means the unit runs firmware without this
fix, or the write failed. `bf=1` in the boot line means the RTC ran on its
backup supply since the previous boot. `blf` is the backup-low flag and can
legitimately be 1, so check the PWRMNG bits, not the whole byte.

## The unverified latch

Suspicion now outlives the boot. `clock_trust` keeps a latch in NVS
(`time_trust/unverified`). The boot sets it whenever its clock is a guess:

- the RTC calendar is invalid or unreadable,
- the RTC reads valid but is behind `flash_time`, which then replaces it,
- OSF and the calendar read disagree, or
- the clock is behind the high-water mark and the floor is adopted, or
- the I2C bus did not come up, so the RTC could not be read at all.

SNTP also sets it when it cannot write the accepted time back into the RTC
(a failed write, OSF on read-back, or an RTC that is unavailable this boot):
the RTC then still holds a time that disagrees.

Two things clear it, both only after the verified time is in the RTC: an SNTP
sync whose RTC write-back succeeded, and an operator set (serial `rtc set`,
which the flash GUI uses, or MQTT `set_time`).

```mermaid
stateDiagram-v2
    [*] --> Verified
    Verified --> Unverified: boot clock is a guess<br/>(invalid RTC, flash_time, OSF disagreement,<br/>or high-water floor adopted)
    Unverified --> Unverified: restart<br/>(RTC now reads valid, still suspect)
    Unverified --> Verified: SNTP written back to the RTC,<br/>or operator set (for the next boot)
    Verified --> Unverified: SNTP accepted but<br/>not written back to the RTC
    Verified --> Verified: restart with a valid RTC
```

A boot that started suspect stays suspect until it restarts, even after SNTP
or an operator corrects it: data stamped before the correction is not
trustworthy, and `suspect` describes the boot. The next boot starts clean if
the clear reached NVS and that boot does not fall back again.

### Order of writes

The latch is only useful if it is in NVS before a guess reaches the RTC, and
still there until the correction does. The boot therefore:

1. reads the RTC and puts it, or `flash_time`, into the system clock only;
2. runs the trust guard, which sets the latch and may adopt the floor;
3. writes the fallback into the RTC only if the latch is known to be in NVS.
   Otherwise the fallback stays in the system clock and the hourly RTC readback
   is disabled, so the stale calendar cannot come back;
4. starts SNTP only after step 2, even if Wi-Fi had an address earlier, and
   only from one caller.

When SNTP syncs, the system clock takes the new time and the source becomes
`sntp` straight away. The latch is cleared only if the RTC write-back then
succeeds and the clear reaches NVS. Any other write-back result sets the latch
and stops the hourly RTC readback until a verified RTC write (SNTP or an
operator set) resumes it. The readback is also held off while SNTP or an
operator writes the clock, so a readback already in flight cannot apply a
stale RTC sample afterwards.

```mermaid
flowchart TD
    A[boot] --> B{RTC calendar valid,<br/>not behind flash_time,<br/>and OSF agrees?}
    B -->|no| S["the clock is a guess<br/>(flash_time, if used, goes into<br/>the system clock only)"]
    B -->|yes| C{latch set in NVS?}
    C -->|yes, or unreadable| S2[suspect, source rtc]
    C -->|no| D
    S --> L[suspect, set latch]
    L --> D{clock below<br/>high-water mark?}
    S2 --> D
    D -->|yes| H[adopt floor: source hwm, suspect, set latch]
    D -->|no| F{fallback to write?}
    H --> F
    F -->|no| RB[start hourly RTC readback]
    F -->|yes| W{latch durable?}
    W -->|yes| WR{RTC write OK?}
    W -->|no| WN["keep it in the system clock,<br/>no hourly RTC readback"]
    WR -->|yes| RB
    WR -->|no| WN
    RB --> N
    WN --> N
    N[SNTP sync: source sntp] --> X{RTC write-back OK?}
    X -->|yes| V["clear latch, readback on<br/>(this boot keeps its suspect flag)"]
    X -->|no| K["set latch, readback off"]
```

The RAM copy of the latch has three states: set, clear and unknown. A failed
read or write makes it unknown, and the next set or clear then always goes to
NVS. An unreadable latch counts as set for the boot.

### What a suspect clock changes

- Telemetry reports `health.clock.suspect: true` for the whole boot, including
  after SNTP or an operator set (see [mqtt-payload.md](mqtt-payload.md)).
- Power protection treats an RTC or high-water clock that is suspect as not
  valid, so brownouts recorded then carry no UTC and are ordered by boot count.
  Once SNTP syncs, the current clock counts as valid for power protection even
  though telemetry still reports suspect (see [power-protect.md](power-protect.md)).
- Uploads are not blocked. `sync_runner` needs only a clock past 2024.

A unit whose network blocks NTP keeps booting suspect after a fallback until an
operator sets the time; the boot after the set is the first to report
`suspect: false`. That is the intended trade: a guessed clock is not reported
as a known one.

### Limits

- **Units that already trusted a guess.** Firmware before this change never
  wrote the latch. A unit whose RTC already holds a fallback written by older
  firmware, still readable, not behind `flash_time` and not behind the
  high-water mark, upgrades to `suspect: false`. Verify
  the clock on such units (SNTP or an operator set) instead of relying on the
  flag, and treat their earlier data as the field analysis found it.
- **An operator set cannot lower a future high-water mark.** Only SNTP may
  lower it. A unit whose floor ran ahead and is corrected by hand re-adopts the
  floor, and re-latches, on its next offline boot.
- **NVS failure with a running RTC.** If the latch cannot be written, a guessed
  RTC that still reads valid keeps ticking. After a long enough time without
  NVS, it can pass the high-water mark while still wrong, and the next boot
  trusts it. Only a working NVS prevents that.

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
| Before the RTC fix | first revision of this change, without the PWRMNG write | `ctrl3=0xe0 pwrmng=7 switchover=OFF` |
| After the RTC fix | first revision | `ctrl3=0x00 pwrmng=0 switchover=standard` |
| RTC set ~20 h behind, restart, no NTP | first revision with an unreachable NTP server | `CLOCK ROLLBACK ... adopted durable floor`, `source hwm, suspect yes` |
| Restart again, no NTP | same | latch warning, `source rtc, suspect yes` (before the fix: `suspect no`) |
| RTC set behind, restart with NTP | first revision | rollback, then SNTP: `source sntp, suspect yes` |
| Restart | first revision | `source sntp, suspect no`: the latch was cleared |

The host test `tests/test_clock_trust.py` replays the AIKO sequence against
the production `clock_trust.c` with a fake NVS. It injects a latch set that
fails, an erase that fails, an unreadable namespace and a mutex timeout, and
covers SNTP without a verified RTC write-back. `nvs_commit` failures are not
injected, and the boot write ordering and SNTP callback in `app_main.c` are
not host-tested. A physical power-off retention test has not been run yet.
