# Schedule releases and authoring

The field schedule catalog is an independent release unit. Firmware tags remain
`vX.Y.Z`; changes confined to `schedule/**` produce `schedule-vX.Y.Z` without
bumping firmware. Every catalog entry is published as the exact authored YAML
plus a schema-1 manifest containing its SHA-256, byte length, firmware
compatibility, immutable URL, and unchanged `script_update` command object.

Host tests under `tests/` belong to neither release unit. Changes there retain
the firmware validation build and its release checks, but do not request a new
firmware or schedule version. Mixed changes that also touch production paths
still participate in the appropriate release. Release analysis and notes use
the same path filter, so a later release cannot pick up a test-only commit.

The initial catalog contains:

| Name | Purpose |
| --- | --- |
| `default.yaml` | Multi-channel steady-state, spectra, saturating-flash, edge, and health jobs; spectra read calibrated PAR with AMBIT cmd 35 (see [PAR: cmd 31 and cmd 35](#par-cmd-31-and-cmd-35)) |
| `legacy_1hz_spec.yaml` | Channel-0 spectra at 1 Hz around daylight and 10-minute fallback outside it |
| `qe_multichannel.yaml` | `default.yaml` plus a PAR read before every MPF and a twice-daily qE induction/relaxation sequence (10:00 and 16:00 local) |
| `actions.schema.json` | JSON Schema generated from the firmware action table |

Devices install every selected asset as `/littlefs/schedule.yaml`. Installation
downloads or serial-stages `schedule.yaml.new`, checks its SHA-256, compiles it
with the same parser and action catalog used by the runner, retains the previous
file as `schedule.yaml.bak`, and atomically swaps it. `schedule release` reports
the active file SHA and the existing `script_*` provenance tuple.

## Document header

Every schedule begins with the namespaced schema constant:

```yaml
schema: jii.ambyte-schedule/v1-draft
id: urn:jii:schedule:example       # optional provenance
version: 1.0.0                    # optional provenance
workbookVersionId: 01234567-89ab-cdef-0123-456789abcdef  # optional
name: example                     # optional display name
description: A readable note.     # optional
macros:                           # optional; ≤ 8 entries
  - id: 47b03f78-a0d4-4b1d-bcd6-6e0b7d470040  # uuid, required per entry
    name: ambyte-trace            # required; ≤ 47 chars, [A-Za-z0-9_.:-] only
    filename: macro_8feac276a118  # required; ≤ 47 chars, [A-Za-z0-9_.:-] only
    when:                         # optional; ≤ 4 AND-ed conditions
      - field: schema             # closed set, see below
        op: eq                    # eq | neq
        value: ambit.trace/3      # ≤ 47 chars, [A-Za-z0-9_.:/-] only
```

`workbookVersionId` and `macros` are not authored by hand: whatever installs
the schedule onto a device (the flash GUI or the fleet deploy tool) resolves
the experiment's pinned workbook version and stamps them, so one generic YAML
stays valid for every experiment. The firmware carries them as provenance and
publishes them verbatim in every MQTT envelope (`workbook_version_id` and
`macros`, see `docs/mqtt-payload.md` §2); the platform keys per-row macro
execution on `macros[].id` + `workbook_version_id`. The character restriction
exists because the envelope splices the strings without JSON escaping.
`macros:` entries with unknown keys, non-string values, or a non-uuid `id`
are compile errors, as is a ninth entry.

### Per-macro `when:` routing

The platform writes one output row per (published row, macro), so a macro
that only makes sense for one payload family would otherwise fill its table
with empty rows. `when:` is how a macro says which rows it applies to: a
block sequence of at most 4 `{field, op, value}` mappings, **all** of which
must hold for the publisher to list that macro in a row's envelope. A macro
with no `when:` applies to every row, which is what every schedule stamped
before this feature does, so nothing already in the field changes behaviour.

- `field` is one of `schema`, `tag`, `channel`, `device`, `sensor_id`,
  `protocol.name`, `protocol.tag`. Anything else is a compile error: an
  unaddressable field would misfire silently on every row instead of failing
  at install.
- `op` is `eq` or `neq`. `gt`/`lt`/`gte`/`lte` are rejected with an explicit
  "not supported yet" error rather than being accepted as string comparisons.
- `value` is a string of `[A-Za-z0-9_.:/-]`, ≤ 47 chars. `/` is in the set
  only here, because schema ids like `ambit.trace/3` need it; macro
  `name`/`filename` keep the narrower alphabet.
- An **absent** field makes `eq` false and `neq` true, so a "legacy v2 rows
  only" macro is four `schema neq` conditions, exactly filling the cap.

`when:` is not hand-authored either: the flash GUI compiles it from the pinned
workbook version's BRANCH cells, mapping each path whose `gotoCellId` is a
macro cell into that macro's conditions (`flash_gui/openjii_client.py`
`_compile_macro_routing`). Two rules decide what happens to a path:

- **Skipped**, leaving the macro unrouted (= applies to every row): paths that
  lead anywhere but a macro cell, paths with no `gotoCellId`, and paths whose
  conditions read a cell other than the schedule command cell. That last one
  is deliberate — one workbook legitimately drives the mobile flow and the
  Ambyte at once, and a mobile branch into a shared macro cell must not fail
  the Ambyte install. A conditionless path (the branch's default) likewise
  compiles to "every row", which is why `defaultPathId` needs no special
  handling.
- **Fails the install**: content the device cannot express on a path it would
  otherwise compile — an unknown field, an ordering operator, more than four
  conditions, or two paths targeting one macro (the device holds a single
  AND-ed set per macro, so web-side OR routing is not representable).

Branch compilation runs only when the firmware about to be flashed is at or
above `schedule_stamp.MACRO_WHEN_MIN_FW`. Below it — and for an unknown
version, which fails closed the same way — the branches are not read at all
and the same macros are stamped without `when:`, so a fleet that will never
evaluate the routing cannot be blocked by a workbook it cannot express. See
`docs/mqtt-payload.md` §2.1 for the resulting wire shapes.

Per-device latitude, longitude, timezone, deployment, and identity belong in
NVS `device_config`; never fork a schedule per site for those values.

Set site facts through one of three supported paths:

- Provisioning: pass `--lat`, `--lon`, and optional `--deployment` to
  `tools/build_nvs_image.py`, or enter the same values in the flash GUI.
- Console: `sync loc 52.173 5.819` persists latitude and longitude. Its optional
  numeric timezone offset is runtime-only; persist an IANA zone separately with
  `cfg set timezone Europe/Amsterdam`.
- MQTT: publish the retain-safe command
  `{"type":"set_location","id":"site-a","lat":52.173,"lon":5.819,"deployment":"greenhouse-a"}`.
  The `set_location_result` reply echoes the persisted deployment tag.

All three paths write one fixed, versioned `device_cfg/site_state` NVS blob, so
latitude, longitude, and deployment cross a power loss as one tuple. Firmware
still reads the former individual keys as a read-only compatibility fallback
for already-provisioned devices; the next explicit site write migrates them.

## YAML subset

The device accepts indented block mappings and sequences, comments, quoted or
plain strings, integers, floats, `true`/`false`, durations, and `HH:MM` values.
Flow collections (`{...}` and `[...]`) are deliberately rejected so released
schedules remain readable diffs rather than JSON embedded in YAML. The limits
are 16 KiB, 256 characters per line, nesting depth 6, 512 nodes, and an 8 KiB
scalar-string arena.

Anchors, aliases, merge keys, tags, block scalars, multiple documents, tabs,
escapes other than quote/backslash, and YAML's
`yes`/`no` booleans are rejected. Unknown keys are errors. Run the host compiler
before release:

```sh
sched_host --check schedule/default.yaml
sched_host --simulate schedule/default.yaml \
  --date 2026-06-21 --tz-offset-s 7200 --lat 52.173 --lon 5.819
```

## Jobs, triggers, and gates

Jobs run in file order; steps within a job run sequentially. Every job has
`schedule:` and `steps:`. Available triggers are:

- `cron: "m h dom mon dow"` using conventional five-field cron.
- `cron: "s m h dom mon dow"` using the common seconds-first extension for
  one-second and other sub-minute cadences.
- `solar: sunrise|sunset` with an optional signed `offset`; this is the sole
  schedule extension because a cron expression cannot know site-dependent
  solar times.
- `boot`, once after the clock is trusted.
- `dispatch`, only by `schedule run <job>` or MQTT `schedule_run`.

Cron supports stars, comma-separated lists, ranges, steps, month names, and
weekday names. Day-of-month and day-of-week follow Vixie cron's OR rule when
both are restricted. `L`, `W`, `#`, and `@` extensions are not supported.
Regular seconds-first cron grids are armed on monotonic deadlines, so small RTC
corrections do not stretch acquisition cadence. Five-field cron retains normal
calendar and DST semantics.

Wall-cron due times stay on the scheduler's whole-second grid. The grid is
anchored to the wall second sampled when the runner starts, so it is whole
seconds of that sample, not necessarily of true UTC, and it is re-anchored
after a clock step. The next due is projected
from the start of the grid second in which the previous run fired, not from the
fire time itself, so wake latency never carries into the next due. Jobs due in
the same second therefore become eligible in the same poll and run one after
another in file order; a later job starts when the earlier ones finish. Before
December 2026 each run added its latency, and jobs drifted apart until the
offset wrapped: a `*/10` saturating flash meant to run in the same minute as an
every-minute `steady_state` ran 3 s or 50 s apart from it.

```mermaid
sequenceDiagram
    participant D as Due grid (anchored seconds)
    participant R as Runner poll
    participant A as steady_state (* * * * *)
    participant B as saturating_flash (*/10 * * * *)
    D->>R: 12:10:00 both due
    Note over R: poll wakes at 12:10:00.007 (wake latency)
    R->>D: re-arm both from grid second 12:10:00, not .007:<br/>steady_state 12:11:00, saturating_flash 12:20:00
    R->>A: run (about 47 s)
    R->>B: run after A and any job between them in file order
    Note over D: at 12:20:00 both are due in the same poll again
```

Cron schedules jobs at whole-second resolution. For higher sampling rates,
set the frequency inside a protocol segment, for example `freq: 1000`.
New installs accept up to 2000 Hz. See [Run limits](#run-limits).

Every job may be dispatched manually regardless of its declared triggers.
Optional `when.window` accepts `day`, `night`, or explicit `from`/`to` edges.
Explicit sun windows must state `unresolved: run|skip`; use `skip` for fast
measurement and `run` for a safe fallback cadence. `overlap` is `skip`,
`queue-one`, or `reject`; `missed` is `skip` or `run-once`. Gated jobs fire once
on window entry unless `on_enter: false` is set.

## Actions

`channels` is optional for all AMBIT actions. When absent, the action probes all
four ports and operates on every channel that answers; do not hard-code channel
lists in site-independent schedules.

| `uses` | Inputs |
| --- | --- |
| `ambit/trace` | required `protocol`; optional `channels`, `hold_window`, `tag`, `deadline_margin` |
| `ambit/spectrum` | optional `channels`; optional `raw` (default `false`; `true` = AMBIT cmd 35 → `ambit.spectrum/2`, needs AMBIT fw ≥ 1.2.0, older AMBITs fall back to cmd 31) |
| `ambit/leaf-temp` | optional `channels` |
| `ambit/actinic` | optional `channels`; required `level` and bounded `duration` |
| `device/status-report` | optional flat `tags` map |
| `db/store-event` | optional `channel`, flat `data` and `metadata` maps, and `kind` |
| `device/log` | required `message` |
| `device/sleep` | required `duration`, at most 60 seconds |

Protocols used by `ambit/trace` are declared at top level as named arrays of
segments. Each segment requires `pulses`, `freq`, and `actinic`; `type`,
`far_red`, and `subsampling` are optional.

### Run limits

New installs check every declared protocol, including any that no job uses.
The same limits apply to `schedule validate` and to `sched_host --check`,
`--simulate` and `--budget`. A refusal identifies the line, column and first
failed rule. The current schedule stays in place.

| Rule | Limit | Why |
| --- | --- | --- |
| Segment type | 1 or 2 | The AMBIT skips type 0, but the v3 writer rejects the whole segment list and routes the trace to the v2 fallback. |
| Segment frequency | At most 2000 Hz | The paced engine (AMBIT firmware 1.4.0 and later) rejects faster lines. The same install limit covers devices with older free-run sensors. |
| Pulses per protocol | At most 1999 | The main series must fit in the AMBIT sample buffer. |
| Estimated upper bound for `ambit.trace/3` | Below 63,000 B | The 63,000 B buffer also holds the terminating NUL. |

On boot, start or reload, the runner uses the original compiler rules for
`/littlefs/schedule.yaml`. If only a new install limit fails, it logs one
warning with the first violation and runs the installed program. Its source
remains `INSTALLED`. This preserves existing experiments across firmware
updates. An unreadable file or a failure under the original compiler rules
still selects the embedded fallback.

```mermaid
flowchart TD
    A["Staged schedule"] --> B{"Compiles and passes install limits?"}
    B -- no --> C["Refuse install and keep current schedule"]
    B -- yes --> D["Swap validated file into place"]
    D --> E["Runner start or reload"]
    F["Boot after firmware update"] --> E
    E --> G{"Installed file compiles under original rules?"}
    G -- "missing or invalid" --> H["Run embedded default"]
    G -- yes --> I{"Passes install limits?"}
    I -- no --> J["Warn once about first violation"]
    J --> K["Run installed file"]
    I -- yes --> K
```

The size estimate assumes the scheduled trace uses only arrays 0 through 9,
with recorded sample times or free-run times calculated with `tick_factor`
at most 1. It allows up to 1.25 times the nominal run time plus 5 s. Nominal
run time for sizing includes 500 ms of setup and 100 ms per segment in
addition to the pulse train. The estimate allows five digits per count and
one temperature reading at startup, then at most one every 2 s, up to 512.
A far-red segment can slow the entire run. If any segment uses far-red, the
estimate allows four integer digits for every time in seconds (the full
uint32 microsecond range) and all 512 temperatures.

A trace can fit on a particular sensor even when its estimate exceeds the
limit. For example, a free-run sensor can use a start time and a regular
interval instead of a timestamp per point. To reduce the estimate, use
fewer pulses or change `subsampling` from `1` to `0` (omit optional series)
or `2` (one average per complete group of eight pulses in a segment).

The existing v2 fallback still applies when a response cannot be encoded
as v3, including outside these assumptions. Storage can still fail. If the
runner fetches a trace but cannot store it, it logs a warning with the
channel and point count. The fetch still counts as complete so later steps,
including a step that turns off persistent light, can run.

`sched_host --budget` prints the protocol estimates and sums the commanded
light over the steps of each job.

```sh
sched_host --budget schedule/default.yaml
sched_host --budget schedule/default.yaml \
  --date 2026-06-21 --tz-offset-s 7200 --lat 52.173 --lon 5.819
```

```text
# limits per run: 2000 Hz, 1999 pulses, 63000 B payload buffer including NUL
protocol             segs pulses max_hz   pulse_s  led_on_s  max_led payload_B   cap
SS                      1     45      1    45.000     0.000        -      5370    8%
MPF                     6    180    100     9.000     1.000  raw 250     12563   19%
# commanded light summed over job steps, excluding light persisted between runs
# an AMBIT outside a step's channels receives less; pulse_s is nominal even for far-red
job                  traces   pulses   pulse_s  led_on_s |  fires     pulses    pulse_s   led_on_s  (1 day)
steady_state              1       45    45.000     0.000 |   1439      64755    64755.0        0.0
saturating_flash          1      180     9.000     1.000 |    102      18360      918.0      102.0
dark_edge                 1      180     9.000     1.000 |      2        360       18.0        2.0
total                                                    |             83475    65691.0      104.0
```

`pulses` counts measuring pulses. `pulse_s` is the sum of pulses divided by
frequency for each segment. It stays nominal even when far-red pacing
stretches the run. `max_led` shows the strongest authored raw DAC code or PAR
level (µmol m⁻² s⁻¹), or both when a protocol mixes them.

For trace segments, `led_on_s` counts nominal time at raw DAC codes 4 to 255
or positive PAR levels 1 to 9999. The AMBIT turns raw codes 1 to 3 off in a
trace. The job total adds the requested duration of each nonzero
`ambit/actinic` step before the device rounds to 100 ms units. Each step
counts once. An AMBIT excluded by a step's `channels` list receives less.
Light persisted between runs is excluded. With `--date`, the right-hand
columns multiply each job's totals by its simulated firings.

### Measuring pulses are weakly actinic at high rates

The measuring LED lights the leaf for a few microseconds per pulse, so its mean
intensity grows with `freq`. On a bench leaf in room light (AMBIT fw 1.5.0,
2026-12-19) fluorescence rose about 1 % during 0.2 s at 100 Hz, 3 % at 250 Hz
and 11 % at 2000 Hz, with the reference channel flat. A fast segment is
therefore a light treatment as well as a measurement. Recorded sample times
make the onset visible to 0.5 ms, and a segment boundary adds a gap of about
10 ms in which no pulse is fired.

Protocols may set `persist: true` to keep the actinic LED state between runs.
After attempting any persistent trace, stopping this firmware's runner resets
the shared AMBIT bank and waits five seconds for application startup, which
disables the LEDs. This discards unfinished and buffered traces on all channels,
including on an in-place schedule replacement. Cleanup also covers a lost
trigger acknowledgement and a stop between actions. A stop that times out
remains in progress; a replacement runner cannot start until cleanup finishes.

`ambit/actinic` with `level: 0` uses an off-only command; it does not pulse the
LED. Both fixes require an **ambyte firmware update**. Updating only the YAML
does not fix older firmware's 4 mA zero-current pulse or its persisted-light
hazard on an in-place stop. Existing AMBIT firmware already supports the wire
command and boot-time LED shutdown used here.

`db/store-event` scalar values may use device placeholders: `$deployment`,
`$lat`, `$lon`, `$tz`, `$boot_epoch`, `$uptime_ms`, `$sd_ready`, and the current
job's `$job.runs`, `$job.failures`, `$job.skipped`, and `$job.fail_streak`.

### PAR: cmd 31 and cmd 35

`ambit/spectrum` reads PAR one of two ways, and they are different quantities.
Every catalog schedule except `legacy_1hz_spec.yaml` uses `raw: true`.

```mermaid
flowchart LR
    S["ambit/spectrum step"] --> R{"with: raw"}
    R -- "false (schema default)" --> C31["AMBIT cmd 31<br/>PAR = legacy sum × spec_coef"]
    R -- "true (default.yaml, qe_multichannel.yaml)" --> FW{"AMBIT fw ≥ 1.2.0?"}
    FW -- yes --> C35["AMBIT cmd 35<br/>PAR = par_slope × tier-2 + par_intercept<br/>+ quality flags"]
    FW -- no --> C31
    C31 --> P1["ambit.spectrum/1"]
    C35 --> P2["ambit.spectrum/2<br/>quality.tier3_stored, par_weight_fit"]
```

The Calibratron has written cmd 35's tier-3 `par_slope`/`par_intercept` instead
of `spec_coef` since 2026-08-18 and leaves `spec_coef` at 1.0. On every AMBIT
calibrated since then, cmd 31's PAR reads about 4.3× too high; cmd 35 applies
the stored calibration on the AMBIT. Read `quality.tier3_stored` on each
`/2` row: `false` means the AMBIT was never swept and its `par` magnitude is not
calibrated. `par_weight_fit` stays `false` until the tier-2 weights are fitted
on AMBIT optics, so cmd-35 PAR is reported as provisional either way.

```mermaid
sequenceDiagram
    participant Op as Operator
    participant G as Ambyte (fw ≥ 2.6.0)
    participant A as AMBIT
    Op->>G: script_update default.yaml (version filter gte 2.6.0)
    G->>G: compile, swap /littlefs/schedule.yaml
    loop every 5 min in daylight (spectra job)
        G->>A: cmd 35 get_spec_raw
        A-->>G: raw counts, exposure, flags, tier-3 PAR
        G->>G: store ambit.spectrum/2
    end
    Note over Op,G: fw < 2.6.0 rejects the unknown `raw` input<br/>and keeps its current schedule
```

The first `/2` rows from a field canary (ambyte 2.18.0, AMBIT 1.4.0) show every
AMBIT, including three calibrated before 2026-08-18, with its tier-3 calibration
stored:

![First ambit.spectrum/2 rows after the switch](images/schedule-par-cmd35/canary-spectrum2.png)

Deliver a `raw: true` schedule with a `gte 2.6.0` firmware filter, and give
the receiving workbook a `schema == ambit.spectrum/2` route. The firmware's
embedded fallback, `components/sched_runner/default.yaml`, is a separate copy
and still reads cmd 31 until a firmware release adopts the change.

## Examples

All-present spectrum every five minutes during daylight:

```yaml
schema: jii.ambyte-schedule/v1-draft
id: urn:jii:schedule:day-spectrum
jobs:
  spectrum:
    schedule:
      cron: "*/5 * * * *"
    when:
      window: day
    steps:
      - uses: ambit/spectrum
```

Fail closed to a slow cadence when sunrise cannot be resolved:

```yaml
schema: jii.ambyte-schedule/v1-draft
id: urn:jii:schedule:windowed-spectrum
jobs:
  fast:
    schedule:
      cron: "* * * * * *"
    when:
      window:
        from: sunrise-1h
        to: sunset+1h
        unresolved: skip
    missed: skip
    steps:
      - uses: ambit/spectrum
        with:
          channels:
            - 0
  slow:
    schedule:
      cron: "*/10 * * * *"
    when:
      window:
        from: sunset+1h
        to: sunrise-1h
        unresolved: run
    steps:
      - uses: ambit/spectrum
        with:
          channels:
            - 0
```

For the complete shipped examples, comments, and precise defaults, read
`schedule/default.yaml` and `schedule/legacy_1hz_spec.yaml`. The generated
`schedule/actions.schema.json` is the machine-readable action contract.
