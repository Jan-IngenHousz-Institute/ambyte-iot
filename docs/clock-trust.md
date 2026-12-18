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
- the clock is behind the high-water mark and the floor is adopted,
- the RTC was paused when the boot started (Control_1 STOP set, left by a reset
  in the middle of an RTC write while the chip stayed powered). The boot
  leaves it paused, so a further reset before the latch is saved still finds
  it, and treats the calendar as invalid. The next RTC write (the boot
  fallback, SNTP or an operator set) tries to restart it; that I2C write can
  fail too. The calendar counts again only once a write verifies, or
- the I2C bus did not come up, so the RTC could not be read at all.

SNTP also sets it when it cannot write the accepted time back into the RTC and
read it back (a failed write, a read-back that differs from the written time,
OSF on read-back, or an RTC that is unavailable this boot): what the RTC holds
is then unverified. This sets only the latch for the next boot. The running
boot's `suspect` flag does not change, because SNTP has just given it a good
clock. An operator set that reaches the RTC and fails to verify sets the latch
too, since the calendar may hold part of the write. Only the setter's
refusals before the write (a bad date, no RTC this boot, the RTC lock busy)
leave the latch as it was. After an unverified write, hourly readback stays off
until the next verified write. The next boot still starts from whatever
valid-looking time the RTC holds, before it checks the latch, though
`flash_time` and the high-water mark can still replace it. If the latch reached
NVS, that boot reports `suspect`.

Two things clear it, both only after the verified time is in the RTC: an SNTP
sync whose RTC write-back was verified, and a verified operator set (serial `rtc set`,
which the flash GUI uses, or MQTT `set_time`; both accept 2024 to 2099).

```mermaid
stateDiagram-v2
    [*] --> Verified
    Verified --> Unverified: boot clock is a guess<br/>(invalid RTC, flash_time, OSF disagreement,<br/>or high-water floor adopted)
    Unverified --> Unverified: restart<br/>(RTC now reads valid, still suspect)
    Unverified --> Verified: verified SNTP write-back<br/>or operator set (for the next boot)
    Verified --> Unverified: SNTP or operator write<br/>to the RTC not verified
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
   only from one caller. A start deferred until then runs only if the same
   Wi-Fi link is still the current one and has had an address (`GOT_IP`)
   since its last disconnect; a disconnect cancels it and the next `GOT_IP`
   starts SNTP. A DHCP lease lost without a disconnect is not detected.

When SNTP syncs, the system clock takes the new time and the source becomes
`sntp` straight away. The latch is cleared only if the RTC write-back is
verified and the clear reaches NVS. A write-back counts as verified when the
calendar reads back at the written second, or up to two seconds later. Any
other result sets the latch and stops the hourly RTC readback until a verified
RTC write (SNTP or an operator set) starts it again, if its timer can be
started. An operator set that reaches the RTC and does not verify stops readback
the same way. A boot that kept its fallback out of the RTC also leaves readback
off until such a write.

Every access to the RTC chip goes through one lock: reads, writes, the hourly
readback, and the CLI's register reads. The `RTC at boot` line comes from a
copy taken at init. SNTP holds it from its system-clock step through the
write-back and the latch update, and an operator set holds it from the write
through the latch update, so neither can land inside the other. A readback that
was already dispatched when SNTP stopped it checks, under the lock, that
readback is still on, and does nothing otherwise. If the lock cannot be taken
within a second, the write is refused: SNTP drops that sample and tries again
at its next poll, and `rtc set` or `set_time` returns a timeout.

```mermaid
flowchart TD
    A[boot] --> B{RTC calendar valid,<br/>not behind flash_time,<br/>and OSF agrees?}
    B -->|"no, or no RTC / I2C bus down"| S["the clock is a guess<br/>(flash_time, if used, goes into<br/>the system clock only)"]
    B -->|yes| C{latch set in NVS?}
    C -->|yes, or unreadable| S2[suspect, source rtc]
    C -->|no| D
    S --> L[suspect, try to set latch]
    L --> D{clock below<br/>high-water mark?}
    S2 --> D
    D -->|yes| H[adopt floor: source hwm,<br/>suspect, try to set latch]
    D -->|no| F{RTC present?}
    H --> F
    F -->|no| NR[no RTC readback this boot]
    F -->|yes| F2{fallback to write?}
    F2 -->|no| RB[start hourly RTC readback]
    F2 -->|yes| W{latch known in NVS?}
    W -->|yes| WR{RTC write verified?}
    W -->|no| WN["keep it in the system clock,<br/>readback off until a verified write"]
    WR -->|yes| RB
    WR -->|no| WN
    RB -.->|if online| N
    WN -.->|if online| N
    NR -.->|if online| N
    N[SNTP sync: source sntp,<br/>this boot keeps its suspect flag] --> X{RTC write-back verified?}
    X -->|yes| V["try to clear latch,<br/>try to restart readback"]
    X -->|no| K["try to set latch, readback off"]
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
operator sets the time; the boot after the set is the first that can report
`suspect: false`, provided the clear reached NVS and that boot does not fall
back again. That is the intended trade: a guessed clock is not reported
as a known one.

### Limits

- **A reset between an RTC write and saving its result.** Boot fallbacks are
  safe: the latch is saved before they reach the RTC. SNTP write-backs and
  operator sets on a unit whose latch is clear write first and save the
  outcome after. A reset in between leaves the latch clear, and an NVS write
  that fails when the failure is recorded can too. If the RTC then holds a
  wrong but valid-looking time ahead of `flash_time` and the high-water mark,
  the next boot trusts it. Setting the latch before every such write would
  close this at the cost of two NVS writes per hourly SNTP sync.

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

Captures are under [images/clock-trust](images/clock-trust/README.md). They
were taken on 69863a0, plus one earlier capture of a build without the PWRMNG
write. The sequence on the bench board:

| Step | Build | Result |
| --- | --- | --- |
| Before the RTC fix | this change without the PWRMNG write | `ctrl3=0xe0 pwrmng=7 switchover=OFF` |
| After the RTC fix | 69863a0 | `ctrl3=0x00 pwrmng=0 switchover=standard` |
| RTC set ~20 h behind, restart, no NTP | 69863a0 with an unreachable NTP server | `CLOCK ROLLBACK ... adopted durable floor`, `source hwm, suspect yes` |
| Restart again, no NTP | same | latch warning, `source rtc, suspect yes` |
| RTC set behind, restart with NTP | 69863a0 | rollback, then SNTP: `source sntp, suspect yes` |
| Restart | 69863a0 | `source sntp, suspect no`: the latch was cleared |
| RTC paused (STOP set), restart with NTP | 69863a0 with a test-only `rtc pause` command | paused-at-boot warning, flash-time fallback, rollback floor; SNTP writes the RTC and it runs again |
| Restart | same | `source sntp, suspect no` |

The host test `tests/test_clock_trust.py` replays the AIKO sequence against
the production `clock_trust.c` with a fake NVS. It injects a latch set that
fails, an erase that fails, an unreadable namespace and a mutex timeout, and
covers SNTP without a verified RTC write-back and each operator-set outcome.
`tests/test_rtc_api.py` runs the production RTC API and PCF2131 driver against
fake registers, a fake lock that can act as a second task, and a fake timer. It
covers a register read landing between a failed calendar write and its error
check, a write that reads back a different time, a read-back that times out or
finds OSF set, a busy lock, a readback dispatched before a stop, an unverified
write while readback runs, a failed calendar write leaving the clock stopped,
an RTC found paused at boot, and readback started by an operator set after a boot that refused its fallback. `nvs_commit` failures are not injected, and the boot
write ordering, SNTP callback and operator-set wrapper in `app_main.c` are not
host-tested. A physical power-off retention test has not been run yet.
