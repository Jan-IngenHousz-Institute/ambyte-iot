# Schedule run limits on the Ambyte bench, 19 December 2026

The bench Ambyte `28:37:2F:FF:E7:04` ran two locally bench-signed images in
sequence. The first came from a clean detached checkout of `2f97061`. The
second came from the uncommitted `feat/wasp-protocols` worktree on that base.
Both flashes preserved NVS. The two attached AMBITs reported 1.5.0. Their
firmware was unchanged.

The [run limits](../../schedule-releases.md#run-limits) protect new installs.
The upgrade probe adds a 1500-pulse, 100 Hz protocol called `LONG` to the
v0 bench schedule. Only the dispatch-only job `long_probe` uses it. It was
never dispatched. The probe and v0 share a name and version. Their SHA-256
values and job counts distinguish them.

| Excerpt | What to check |
| --- | --- |
| [Upgrade boot](upgrade-boot.txt) | Main accepted the probe. The fixed build warned once at boot about line 225, column 5 and retained the same installed SHA and 12 jobs. The first automatic steady state hit the attach checks. The next stored on channel 0, then one run stored on both channels. |
| [Refused installs](refused-installs.txt) | A new request ID forced a fresh admission decision on the same probe bytes. The next four files tested 4000 Hz, 2000 pulses, the size estimate for 1500 pulses at 1000 Hz, and a type 0 line in a mixed protocol. Each refusal left the same probe running. Restarting the runner after a refusal logs the warning about the installed probe again. |
| [500 Hz dispatch](wasp-500.txt) | After v0 was restored, one manual dispatch stored 320 points per channel. The trace label is the schedule tag `wasp`. The dispatch, spectrum lines and job counter identify the job. |

The file headings identify the source USB logs. The numbers are 1-based
line numbers in those files, counting LF bytes as line breaks. Carriage
returns and terminal escape sequences are stripped. The numbered lines
include console echoes. Gaps indicate omitted lines. The fixed capture
begins with the USB-open reset after the port reappeared. The interval
immediately after the flash reset was not recorded.

[The manifest](bench-manifest.json) records the signed binary hashes,
the edited component file hashes, the raw capture hashes and the excerpt
hashes. The app version alone cannot distinguish the fixed binary from an
earlier uncommitted build. The repository has no terminal PNG renderer,
so the evidence is provided as text. Raw logs are retained with the
WASP bench report in the 2026-12-19 research capture directory.

The 500 Hz check used v0. The board was then left running the fixed branch
with the 11-job v1 weekend schedule (0.1.0-draft).
