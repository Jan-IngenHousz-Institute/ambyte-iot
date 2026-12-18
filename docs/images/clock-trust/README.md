# Clock trust and RTC switch-over bench excerpts (2026-12-11)

The terminal images show selected real console lines from the dev bench Ambyte
`28:37:2F:FF:E7:04`, powered from laptop USB with a LiPo fitted. Because the
LiPo keeps VDD up, these captures cannot show the calendar surviving a real
power-off; the RTC was instead set behind the persisted high-water mark with
`rtc set`, which reproduces the field fallback path. See
[../../clock-trust.md](../../clock-trust.md).

Each `.txt` beside an image keeps the selected source lines, prefixed with
their original 1-based line numbers in the named capture file. Lines from one
file are excerpts, not one continuous session; numbering restarts with each
file. Carriage returns and terminal escape sequences were stripped. Titles,
wrapping and colours are presentation only: the firmware output is otherwise
unchanged. No line was written to stand in for missing evidence.

The captures were taken on 2026-12-11 against commit 69863a0, except `boot1`,
which is kept from the 2026-12-10 run because it needs a build without the
PWRMNG write. Every build reports `flash-gui-v0.2.32-dirty`: ESP-IDF records
`git describe` when CMake configures, and the build directory was configured
while a test variant's changes were applied. The normal build was rebuilt from
the clean 69863a0 tree without reconfiguring, so its label is stale. Its image
hash is in `bench-manifest.json`, and the image contains neither the
`rtc pause` command nor the test NTP host.

| Image | Firmware | What it shows |
|---|---|---|
| `rtc-switchover` | this branch without the PWRMNG write (`boot1`, 2026-12-10), then 69863a0 (`X0`) | Control_3 reads `0xe0` (PWRMNG 7, switch-over off) at power-on default, and `0x00` (standard switch-over) once `begin()` writes it. `RTC at boot` is the copy read before the write; it shows `0x00` here because the chip kept the value from earlier boots |
| `clock-latch` | test build of 69863a0 whose NTP server is `ntp.invalid`, so SNTP never syncs | `L1`: operator sets the RTC about 20 h behind; the set counts as verified (`suspect no`). `L2`: the boot guard adopts the high-water floor (`source hwm, suspect yes`). `L3`: the RTC reads a valid calendar, and the latch keeps the clock suspect (`source rtc, suspect yes`) |
| `sntp-clears-latch` | 69863a0 as committed, normal NTP pool | `X1`: RTC set behind. `X2`: rollback, then SNTP syncs; the boot stays suspect (`source sntp, suspect yes`) and the latch is cleared. `X3`: no latch warning, `source sntp, suspect no` |
| `paused-rtc` | test build of 69863a0 with a bench-only `rtc pause` command that sets Control_1 STOP | `P1`: STOP set, the calendar stops at 13:03:29. `P2`: boot finds STOP set, treats the calendar as invalid, falls back to the flash time and adopts the high-water floor; SNTP then writes the RTC and it runs again. `P3`: `source sntp, suspect no` |

The `SNTP started (pool.ntp.org, ...)` line in the `ntp.invalid` build's logs
is a fixed string. The `rtc pause` command exists only in that test build and
is not part of the branch.

The board was left on the normal 69863a0 build (bench-signed, see
`bench-manifest.json`), NVS preserved.
