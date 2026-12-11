# Clock trust and RTC switch-over bench excerpts (2026-12-10)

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

All builds report `flash-gui-v0.2.32-dirty`: `git describe` picks up the
flash-gui tag, and `-dirty` means the branch's changes were not yet committed
when it was built. The normal build's sources match the PR's first revision
(79c25a3); the two variants differ from it only as the table says. The review
round that followed changed the order of the latch and RTC writes, deferred
SNTP until after the boot guard, and added the boot copy of Control_3. These
captures predate that round and were not repeated.

| Image | Firmware | What it shows |
|---|---|---|
| `rtc-switchover` | this branch without the PWRMNG write (`boot1`), then this branch (`bootA`) | Control_3 reads `0xe0` (PWRMNG 7, switch-over off) at power-on default, and `0x00` (standard switch-over) once `begin()` writes it |
| `clock-latch` | test build of this branch whose NTP server does not resolve, so SNTP never syncs | `bootA`: operator sets the RTC about 20 h behind; the set counts as verified (`suspect no`). `bootB`: the boot guard adopts the high-water floor (`source hwm, suspect yes`). `bootC`: the RTC now reads a valid calendar, and the latch keeps the clock suspect (`source rtc, suspect yes`). Before this fix `bootC` reported `suspect no` |
| `sntp-clears-latch` | this branch with the normal NTP pool | `bootX0`: RTC set behind. `bootX`: rollback, then SNTP syncs; the boot stays suspect (`source sntp, suspect yes`) and the latch is cleared. `bootY`: no latch warning, `source sntp, suspect no`. Delivery shows `confirmed` once AWS accepted a PUBACK |

The `SNTP started (pool.ntp.org, ...)` line in the test build's logs is a fixed
string; that build pointed SNTP at an unresolvable host.

The board was left on this branch's normal build (bench-signed, see
`bench-manifest.json`), NVS preserved.
