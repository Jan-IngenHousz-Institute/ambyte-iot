# MQTT payload reference (persisted event schemas v3)

This reference defines three persisted-event object families. The AMBIT trace
measurement object is implemented by **two producers**:

- the **Ambyte** envelope builder (`cmd_mqtt_publish_next_event()` in
  [components/device_commands/device_commands.c](../components/device_commands/device_commands.c)
  + the trace adapter in
  [components/ambit_trace/ambit_trace.c](../components/ambit_trace/ambit_trace.c)),
  which decodes the AMBIT's binary FSM arrays and wraps them for MQTT, and
- the **AMBIT firmware's own openJII JSON envelope** (`frontend_json.cpp` in the
  ambit repo), used when a host app drives the sensor directly over serial.

Both must emit the identical *trace measurement object* (§3); they differ only
in the transport-filled fields (§4). The Ambyte also produces the telemetry
and attached-device objects in §9 and §10. This document is normative for
these persisted-event schemas: until the implementations land, the spec wins;
after that, divergence is a bug in whichever side moved.

**Status:** contract. Ambyte firmware **v1.12.0** introduced canonical v3
traces (§3), telemetry (§9), and attached-device inventory (§10), with v2 as
the per-row fallback. Consumers must keep the dual-read rule (§8). The v2
spec is recoverable with `git show c713c52^:docs/mqtt-payload.md`.

| Released Ambyte firmware | Persisted objects emitted | Compiled gateway firmware version |
| --- | --- | --- |
| Through v1.0.5 | v2 only | No STATUS `app_version` field |
| v1.1.0–v1.11.0 (including v1.11.0-recovery) | v2 only | v2 STATUS: `sample[0].metadata.app_version` |
| v1.12.0–v1.12.1 | Canonical v3 trace, telemetry, and device inventory; per-row v2 fallback. Spectrum remains v2. | `ambyte.telemetry/1`: `sample[0].health.software.firmware`; legacy v2 STATUS backlog: `sample[0].metadata.app_version` |
| v2.0.0 and later | Also canonical `ambit.spectrum/1` (§8a); later raw-spectrum support uses `ambit.spectrum/2` (§8b). Per-row v2 fallback remains. | Same telemetry field; legacy v2 STATUS backlog retains `metadata.app_version` |

Leaf-temperature and generic `db/store-event` rows remain v2 on current
firmware (§8), alongside legacy backlog and traces that cannot be represented
as canonical v3. Software health belongs to telemetry/STATUS, so other rows
need not contain a gateway firmware version. The outer `device_firmware` in
both envelopes (§2) is the provisioning/configuration string, **not** the
compiled app version. For older STATUS health stored in `data`, see §11.1.

## 1. Model: store, then publish (unchanged from v2)

The declarative schedule runner measures and stores events through its fixed
action catalog into the append-log event store; the `sync_runner` background task is the sole
publisher and drains the store when MQTT is connected, no UART measurement is
in progress, the power gate is open (always, while a charger is fitted, since
2026-11-13: a charger reading never holds data back; see
[power-telemetry.md](power-telemetry.md)), and the clock is valid
(≥ 2024-01-01 UTC). One stored event (one `measure_id`) becomes exactly one
MQTT message, FIFO. QoS 1, retain 0, publish window of 16 slots / 64 KiB
outstanding; delivery is **at-least-once** and the cloud does not dedupe —
consumers dedupe on (`device_id`, `measure_id`).

## 2. Envelope (outer object — Ambyte only, unchanged from v2 except the two additive optional provenance keys)

```jsonc
{
  "sample": [{ /* exactly ONE persisted event object: §3, §9, or §10 */ }],
  "timestamp": "2026-08-05T21:26:00Z",  // event observation/start time as ISO-8601
  "device_battery": 3.912,              // volts; omitted if never read
  "timezone": "Europe/Amsterdam",       // NVS; omitted if unset
  "workbook_version_id": "1c7b82b5-…",  // optional; present when the installed
                                        // schedule header declares workbookVersionId
  "macros": [                           // optional; the macros of the installed
    { "id": "47b03f78-…",               // header that apply to THIS row
      "name": "ambyte-trace",           // (≤ 8 entries, id always a uuid)
      "filename": "macro_8feac276a118" }
  ],
  "device_id":       "10:00:3B:72:22:44", // Ambyte STA MAC
  "device_name":     "AmbyteOnAir",
  "device_version":  "1",
  "device_firmware": "1"
}
```

`sample` stays an array purely for compatibility with the cloud's `sample:[…]`
ingestion contract; the firmware always sends one element. The envelope
`timestamp` is the **event** time (battery-queued events carry their capture
time, not publish time): `time.start_utc` for `ambit.trace/3`, and
`time.observed_utc` for `ambyte.telemetry/1` and `ambit.device/1`. The other
envelope fields are populated exactly as in v2. `device_battery` is the latest
gateway battery reading at envelope-build time and is not a replacement for
the observation-time value in `ambyte.telemetry/1.health.power`.

`workbook_version_id` and `macros` are the workbook provenance stamped into
the schedule header at install time (the workbook → device → macro loop:
`macros[].id` + `workbook_version_id` is the platform's per-row macro
execution key). Each key is present only when the installed schedule header
declares it; a schedule without them publishes **byte-identically** to before
these fields existed. They are read from the running schedule **at publish
time, not measure time**: a battery-backlogged event measured under schedule
A but published after schedule B was installed carries B's provenance. Macro
`id`/`name`/`filename` characters are restricted to `[A-Za-z0-9_.:-]` by the
schedule compiler, so the envelope splices them unescaped.

### 2.1 `macros` is per row, not per schedule

The platform runs, per published row, exactly the macros that row's envelope
lists, and writes one output row per (row, macro) **even when the macro
returns `{}`**. A device that published one static list on every row would
therefore give a per-family macro (trace / spectrum / telemetry) a table that
is mostly empty. So each header macro may carry a `when:` block of up to 4
AND-ed `{field, op, value}` conditions (`docs/schedule-releases.md`), compiled
from the workbook's branch cells, and the publisher renders **only the macros
whose conditions all hold for the row it is publishing**:

| row (`sample[0].schema`) | `macros` rendered from the same header |
| --- | --- |
| `ambit.trace/3` | `[ambyte-trace]` |
| `ambit.spectrum/1` | `[ambyte-spectrum]` |
| `ambit.spectrum/2` | whatever the workbook's `when:` matches — a `schema == ambit.spectrum/1` branch does NOT match it |
| `ambyte.telemetry/1` | `[ambyte-telemetry]` |
| `ambyte.log/1` (§17) | whatever the workbook's `when:` matches; no released workbook has a branch for it, so these rows land in `clean_data` with no macro, by design |
| a v2 backlog row (no `schema` key) | key omitted entirely |

Consequences for consumers:

- **`macros` may be absent while `workbook_version_id` is present.** That is
  "no macro applies to this row", not "no workbook" — do not treat it as
  missing provenance.
- The conditions are evaluated against `sample[0]` **as stored**, by a bounded
  scanner (`components/payload_codec/payload_scalar.c`), not a JSON parser.
  Only these string leaves are addressable: `schema`, `tag`, `channel`,
  `device`, `sensor_id`, `protocol.name`, `protocol.tag`. Matching is
  depth-exact, so a telemetry row's nested `health.attached_sensors[].channel`
  never answers a top-level `channel` condition.
- An **absent** field makes `eq` false and `neq` true. That asymmetry is what
  makes "every row the four canonical v3 families do not cover" expressible as
  four `schema neq` conditions — v2 backlog rows carry no `schema` at all.
- A macro with no `when:` block applies to every row, which is exactly how
  every schedule stamped before this feature behaves.

The schema belongs to the single `sample[0]` object. Producers MUST NOT put a
schema tag on the outer envelope, mix v2 and v3 keys in one sample object, or
batch multiple stored events into `sample`. Delivery remains at-least-once and
consumers use (`device_id`, `measure_id`) as the event identity (§1).

## 3. The v3 measurement object (normative, both producers)

```jsonc
{
  "schema": "ambit.trace/3",            // REQUIRED. Self-identifying schema tag.
  "measure_id": 26337,                  // transport-filled, OPTIONAL (§4)
  "channel": "uart_1",                  // transport-filled, OPTIONAL (§4)
  "device": "AmbitV003",                // sensor self-identification (ambit_name)
  "sensor_id": "10:91:A8:4F:4F:D4",     // stable AMBIT efuse MAC (see §4)
  "tag": "MEASUREMENT",                 // transport-filled origin enum
  "time": {
    "start_utc": 1785965160359,         // epoch ms, host clock, command start
    "end_utc":   1785965213985,         // epoch ms, host clock, command end (see note)
    "duration_ms": 50386                // sensor-measured run duration (wrap-safe
  },                                    //   diff of the AMBIT's µs tick pair)
  "protocol": {
    "name": "SS",                       // free-form schedule metadata; OPTIONAL
    "id": "b1946ac9-…",                 // registered openJII protocol id; OPTIONAL —
                                        //   present only when the run was launched from
                                        //   a platform protocol. See the delivery note
                                        //   below: no Ambyte-side mechanism exists yet.
    "tag": "edge",                      // schedule label for WHY this run fired;
                                        //   OPTIONAL, additive to `name` (see note)
    "cmd": "arrun 1,0,2,0,0,59,0,1,0,1",// replayable device-vocabulary command
    "segments": [                       // decoded stimulus, one per arrun line
      { "pulses": 59, "freq": 1, "actinic": 0 }   // actinic = post-PAR→DAC byte
    ],
    "cal_version": "6a4356a8",          // CRC32 over the AMBIT calibration struct;
                                        //   join key to the DEVICE_INFO event
    "tick_factor": 0.854,               // point-period scale: true dt = tick_factor/freq
    "gains": [1,1,2,2,1,1],             // OPTIONAL, set-time tracked (no read-back)
    "currents": [55,0,10]               // OPTIONAL, same
  },
  "series": { /* §5 */ }
}
```

Notes:

- `time.start_utc`/`end_utc` bracket the **host command window** (on the
  Ambyte: trigger → fetch complete; `end_utc` can trail the optical end by up
  to one poll interval plus stream time). `duration_ms` is the sensor's own
  measurement window and is the authoritative run length.
- `schema` replaces v2's `"v": 2`. It is a string on purpose: it survives
  SD-card storage and platform exports where topic context is lost, and it
  names the object family, not just a number. Any breaking change to this
  object bumps the suffix (`ambit.trace/4`); additive optional fields do not.
- `device` is the human-readable `ambit_name`; it is mutable and not unique.
  `sensor_id` is the stable identity used with `protocol.cal_version` to join
  the trace to `ambit.device/1`. An Ambyte producer MUST include `sensor_id`.
  A direct/app producer MUST include it whenever the sensor or host exposes the
  efuse identity, and MAY omit it only for a legacy/direct path that genuinely
  cannot obtain that identity. Consumers MUST NOT substitute `device` as a
  stable join key when `sensor_id` is absent.
- Everything under `protocol` describes the **requested** stimulus. An
  interrupted run is not currently marked; consumers detect it by series
  lengths shorter than `segments` promise.
- **`protocol.tag` is a second axis, never a rename of `protocol.name`.** A
  schedule job sets it (the released `dark_edge` job uses `tag: edge`) to say
  *why* a run fired, while `name` keeps saying *what* was run. Firmware ≤ 2.0.0
  wrote the tag into `name`, so every dark-edge trace published
  `protocol.name = "edge"` and its MPF protocol was unrecoverable from the
  payload — a consumer filtering on `protocol.name = 'MPF'` silently missed
  them. Consumers MUST filter protocol on `name` and treat `tag` as an
  additional grouping key. On the v2 fallback route the pair spells
  `metadata.protocol` / `metadata.protocol_tag`.
- **`protocol.id` delivery is future work on the Ambyte path.** On the lean
  ingest topic (no `{protocolId}` segment) this field is the pipeline's only
  protocol attribution — but today **no mechanism delivers a protocol id to
  an Ambyte**: the cloud→device script channel (`DeviceScriptMessage`) has no
  backend sender and carries no protocol id, and the NVS `protocol_id` key is
  static and unused. Until script delivery lands (and gains a `protocolId`
  field the Ambyte stores per job and surfaces via schedule metadata
  `opts.metadata.protocol_id`), Ambyte-path measurements omit `protocol.id`
  and land with NULL protocol attribution on the lean topic — deliberately
  visible here rather than silently "optional". Direct/app-path producers
  fill it from the workbook's protocol context, which exists today.

## 4. Sensor-known vs transport-filled fields

The measurement object is produced twice; fields split by who can know them:

| class | fields | Ambyte path | direct/app path |
|---|---|---|---|
| sensor-known (identical from both producers when available, given §5's encoding rules) | `schema`, `device`, `sensor_id`, `series`, `protocol.segments`, `protocol.cal_version`, `protocol.tick_factor`, `time.duration_ms` | `sensor_id` is REQUIRED from the cached cmd-33 identity; series decoded from the binary FSM arrays; `segments` from the sent run bytes; `cal_version`/`tick_factor` from the cal-struct read | emits `sensor_id` when the sensor/host exposes it; omission is allowed only for a legacy/direct host that genuinely cannot obtain it |
| transport-filled (the sensor has no wall clock or ID counter) | `time.start_utc`, `time.end_utc`, `measure_id`, `channel`, `tag`, `protocol.name`, `protocol.id`, `protocol.tag`, `protocol.cmd`, `protocol.gains`, `protocol.currents` | Ambyte clock, event log, schedule metadata | host app (phone/browser) clock and protocol context |

`measure_id` and `channel` are therefore **optional**: a host without an event
log omits `measure_id` (the pipeline's row hash covers identity) and a host
without multiple ports omits `channel`. The relative-time model (§6) is what
makes this split work: the sensor emits only time relative to run start, and
any host anchors it with `time.start_utc`.

## 5. Series (normative name table)

Each channel is a self-describing object:

```jsonc
"series": {
  "fluo_630_signal": { "u": "count", "t0": 0, "dt": 0.854, "v": [159, 164, …] },
  "fluo_630_ref":    { "u": "count", "t0": 0, "dt": 0.854, "v": [4605, 4604, …] },
  "ambient_sun_vis": { "u": "count", "t0": 0, "dt": 0.854, "v": [670, 678, …] },
  "ambient_leaf_ir": { "u": "count", "t0": 0, "dt": 0.854, "v": [760, 755, …] },
  "leaf_temp":       { "u": "Cel", "t": [0.0, 8.6, 17.1, 25.7, 34.2, 42.8],
                       "v": [25.29, 24.60, …] }
}
```

Fixed mapping from the AMBIT's FSM array index (send order in `PAM.cpp` /
`ambit_array_tag()`), **settled 2026-08-10 — spelled-out names, no
`long_name` attribute**:

| FSM idx | v2 key | v3 series | `u` | content |
|---|---|---|---|---|
| 0 | `env` | `leaf_temp` | `Cel` | MLX90632 leaf (object) temperature, °C, irregular cadence |
| 1 | `s_630` | `fluo_630_signal` | `count` | 630 nm chlorophyll-fluorescence signal, dark-corrected counts |
| 2 | `r_630` | `fluo_630_ref` | `count` | 630 nm fluorescence reference |
| 3 | `sun` | `ambient_sun_vis` | `count` | sun-facing photodiode, visible ambient (ADPD ch1; NOT the AS7341/PAR) |
| 4 | `leaf` | `ambient_leaf_ir` | `count` | leaf-facing photodiode, IR ambient (ADPD ch2; NOT a temperature) |
| 5 | `s_730` | `refl_730_signal` | `count` | 730 nm reflectance signal (IR-enabled runs only) |
| 6 | `r_730` | `refl_730_ref` | `count` | 730 nm reflectance reference |
| 7 | `timing` | — (consumed) | — | µs tick pair → `time.duration_ms`; never emitted raw in v3 |
| 8 *(new)* | — | → `leaf_temp.t` | — | env sample offsets, ms since run start (additive AMBIT array) |

Unit names come from the SenML units registry (RFC 8428): `count`, `Cel`.
Unknown future indices keep the `arr<idx>` fallback — under v3 an unknown
array is emitted as a series object with `u: "count"` and (`t0`,`dt`) of the
main sample clock. (Note: an idx-8-aware AMBIT publishing through a pre-v3
Ambyte shows up as a v2 `arr8` key — those ARE device-recorded env offsets,
and the compat view may use them.) There is still **no derived `fluo`
series** — the ratio is `fluo_630_signal[i] / fluo_630_ref[i]` downstream
(ref 0 → 0).

### Value encoding rules (normative for both producers)

Two independent emitters must produce byte-identical values; therefore:

- **`count` series values are integers in 0…65535.** Producers MUST clamp to
  65535 before emitting — the clamp is part of the contract, not a wire
  artifact. (On the Ambyte path the binary wire already clamps; the AMBIT's
  direct JSON emitter must clamp itself, since its internal values exceed
  uint16.) A value of exactly **65535 means saturated**.
- **`leaf_temp` values**: fixed two fractional digits (`25.29`, `24.60`) —
  the source is centi-°C.
- **`dt`, `t0`, `t` values**: seconds, rendered as `%.4f` with trailing
  zeros then a trailing dot stripped (`0.854`, `2`, `42.8`, `6.832`).
  Consumers must not assume more than 0.1 ms resolution.
- Plain decimal JSON numbers only — no exponent notation, no `NaN`/`Infinity`.
  An unavailable field is omitted, never null (JSON `null` is reserved for
  the envelope's v2-era `channel`/`device` semantics).

## 6. Time model (normative)

Sample *i* of a series is at

```
t_ms(i) = time.start_utc + 1000 · (
            t[i]                     if the series has explicit "t"
          | t0 + i · dt              otherwise )
```

with `t`, `t0`, `dt` in **seconds relative to run start**. A series carries
exactly one of the two forms: explicit `t`, or regular (`t0`,`dt`). There is
no third encoding.

**True sample period.** The nominal `freq` (Hz) in `protocol.segments` is not
the real point rate; the true period is `dt = tick_factor / freq` seconds
(`tick_factor` from the AMBIT calibration, currently 0.854). Producers compute
`dt` — consumers never re-derive it from `freq`.

**Multi-segment runs.** Series arrays concatenate across segments. When all
segments share one `dt`, a single (`t0`,`dt`) covers the run. When segment
frequencies differ, the producer emits **explicit `t`** for the whole series
(segment *k*'s samples continue the timeline: segment *k+1* starts at segment
*k*'s `t0 + n_k·dt_k`). Explicit `t` costs bytes only on mixed-frequency
runs, and keeps every consumer two-form — a piecewise descriptor was
considered and rejected (decision log, §15).

**Subsampled ambient channels.** With subsampling = 2 the ambient series are
the mean of 8 consecutive pulses; the producer emits
`dt' = 8·tick_factor/freq` and `t0' = t0 + 3.5·(tick_factor/freq)` (center of
the 8-pulse window). No consumer special-casing: the series stays
self-describing.

**Worked example** (`arrun 1,0,2,0,0,59,0,1,0,1`; 59 pulses @ 1 Hz,
`start_utc = 1785965160359`):
`dt = 0.854/1 = 0.854 s` → `fluo_630_signal[10]` is at
`1785965160359 + 1000·(0 + 10·0.854)` = `1785965168899` (epoch ms).

**Env timestamps.** `leaf_temp` cadence is irregular, so it always uses
explicit `t`. The offsets come from the AMBIT's array idx 8 (device-recorded).
Until the sensor firmware ships idx 8, the producer emits **estimated**
offsets and flags them:

```jsonc
"leaf_temp": { "u": "Cel", "t": [0, 8.6, …], "t_est": true, "v": [ … ] }
```

The estimator is **normative** (the v2 compat view, §8, must produce the same
numbers). Given `n` = the number of `leaf_temp` values actually received,
`freq₁` = the first segment's nominal frequency, and
`duration_s = time.duration_ms / 1000`:

```
Δ = max(2.0, 8/freq₁)                    // firmware env cadence model
if n > 1 and (n-1)·Δ > duration_s:       // clamp into the measured window
    Δ = duration_s / (n-1)
t_est[k] = k·Δ                           // k = 0 … n-1
```

The anchor is the firmware's pre-loop env sample at run start (`t = 0`);
in-run samples are gated by a 2000 ms minimum spacing on a loop that wakes
every `8/freq` s, hence `Δ = max(2.0, 8/freq₁)`. Runs that are ineligible for
in-run env sampling (actinic ≥ 50, `freq ≥ 50`, or env disabled) produce
exactly one sample at `t = 0`. Estimated times are accurate to about ±Δ;
`t_est` absent means device-recorded. Consumers needing better than ±Δ must
require idx-8 firmware.

## 7. Removed vs v2 (and where it went)

| v2 field | v3 |
|---|---|
| `v: 2` | `schema: "ambit.trace/3"` |
| `startTicks_UTC` / `endTicks_UTC` | `time.start_utc` / `time.end_utc` |
| `timestamp_local` | **removed** — derive from envelope `timezone` downstream |
| `published` | **removed** — publish latency is observable from broker/ingest timestamps; drain health lives in the telemetry heartbeat |
| `cmd_raw` | `protocol.cmd` |
| `metadata.segments` / `cal_version` / `gains` / `currents` | `protocol.*` |
| `metadata.protocol` (free-form) | `protocol.name` (+ optional `protocol.id`, see §3) |
| `metadata.sensor_id` / `device_id` / `deviceID` | `sensor_id` (first present spelling); omit only when the legacy row has none |
| `data.{env,s_630,…}` | `series.{leaf_temp,fluo_630_signal,…}` (§5) |
| `data.timing` | `time.duration_ms` |

## 8. Dual-read rule (v2 ↔ v3 coexistence)

- A persisted event object **with** a `schema` key uses the named schema. A
  trace measurement without it is v2 (`v: 2`, or the pre-rename `startTicks`
  spelling — both exist under v2).
- The platform keeps a compat view normalizing v2 rows to the v3 shape
  (renames per §7; `dt` reconstructed as `0.854/freq` from
  `metadata.segments`; `leaf_temp.t` estimated with `t_est: true`). It maps the
  first present v2 identity spelling in this order: `metadata.sensor_id`,
  `metadata.device_id`, `metadata.deviceID`. A v2 row with none is a genuine
  legacy exception: normalized `sensor_id` is absent and the row cannot be
  joined to inventory by its non-unique `device` name.
- Consumers must accept both shapes indefinitely. Old firmware backlogs on SD
  cards continue to publish v2, and new Ambyte firmware deliberately stores a
  completed trace as v2 when it cannot truthfully construct canonical v3:
  missing sensor identity or calibration timing, an out-of-range tick factor,
  duplicate/anomalous array indices, a known series longer than its decoded
  protocol/time model, or a canonical payload that exceeds its bounded output
  region while the denser v2 representation still fits. The fallback retains
  every raw array, uses `cal_version:null` when unavailable, and includes
  `metadata.sensor_id` whenever identity is known. It has no `schema` key and
  never mixes v2/v3 fields.
- The spectrum action migrated to `ambit.spectrum/1` (§8a); with `raw: true`
  it stores `ambit.spectrum/2` (§8b). Leaf-temperature
  and the generic `db/store-event` schedule action remain permanently v2 unless
  separately migrated. Dual-read and the v2 compat view are therefore
  permanent, not a backlog-drain window.

## 8a. Spectrum object (normative, Ambyte only)

The `ambit/spectrum` schedule action (without `raw`) reads AMBIT cmd 31
(`get_spec`, ASCII vocabulary `get_par`): a ten-bin spectrum plus a PAR scalar.
It has no arrays and no stimulus, so it is its own small family rather than a
degenerate trace. The PAR here is the AMBIT's legacy chain — integer channel
weights scaled by the calibration `spec_coef` — and cmd 31 is frozen against
the deployed fleet. (Earlier revisions of this section said cmd 35; the
firmware never sent 35 until the `raw` input of §8b existed.)

```jsonc
{
  "schema": "ambit.spectrum/1",
  "measure_id": 65928,
  "channel": "uart_0",
  "device": "AD81",                     // sensor self-identification (ambit_name)
  "sensor_id": "3C:DC:75:0D:FD:20",     // OPTIONAL: omitted when identity is uncached
  "tag": "MEASUREMENT",
  "time": { "start_utc": 1788718542591, "end_utc": 1788718542944 },
  "cal_version": "c96cda1b",            // null when calibration is unread
  "observations": {
    "par":      { "u": "umol.m-2.s-1", "v": 0.00 },
    "spectrum": { "u": "count", "v": [0,0,0,0,0,0,0,0,0,0] }
  }
}
```

Notes:

- The `{u, v}` observation shape matches `ambyte.telemetry/1`, not the trace
  `series` shape: these are point reads, not time series, so there is no
  `t0`/`dt`/`t`.
- `cal_version` follows the trace rule — `null` when calibration was never
  read, never a fabricated CRC of `00000000`.
- Until fw 2.0.0 this action emitted the **legacy v2 envelope**
  (`{"v":2,…,"cmd_raw":"get_par","data":{"spec":[…],"par":…}}`), so one
  schedule shipped two payload generations at once. Rows stored before the
  migration keep that shape and are read through the v2 compat view; the
  `cmd_raw` column still records `get_par` for replay.

## 8b. Raw spectrum object `ambit.spectrum/2` (normative, Ambyte only)

With `raw: true`, `ambit/spectrum` sends AMBIT cmd 35 (`get_spec_raw`, AMBIT fw
≥ 1.2.0) and stores `ambit.spectrum/2`. It is a **separate family version**
because its `par` is a different quantity from /1's: the AMBIT's three-tier
chain

```
tint_ms  = (atime+1) * (astep+1) * 2.78e-3           // ms; 99/499 → 139 ms
x[i]     = raw[i] / (gain(i) * tint_ms)              // tier 1, gain = 0.5 * 2^ordinal
s[i]     = max(0, x[i] - spec_offset[i])             // dark offset → clip_mask
spectrum_cal[i] = s[i] * spec_sens[i]                // goal A
par_tier2 = Σ par_weight[i] * s[i]                   // goal B, tier 2
par       = par_slope * par_tier2 + par_intercept    // goal B, tier 3
```

Slots 0–3 (F1–F4) divide by `gain_low`; slots 4–9 (F5–F8, NIR, Clear) by
`gain_high`. Never average /1 and /2 `par` values under one column.

```jsonc
{
  "schema": "ambit.spectrum/2",
  "measure_id": 65929,
  "channel": "uart_0",
  "device": "AD81",
  "sensor_id": "3C:DC:75:0D:FD:20",     // OPTIONAL, as in /1
  "tag": "MEASUREMENT",
  "time": { "start_utc": 1788718543000, "end_utc": 1788718543400 },
  "cal_version": "c96cda1b",            // null when calibration is unread
  "exposure": { "atime": 99, "astep": 499, "gain_low": 2, "gain_high": 2, "tint_ms": 139.000 },
  "quality": {
    "flags": 0,                          // raw wire word, reserved bits included
    "saturated": false,                  // bit0: a channel at digital full scale
    "clipped": false,                    // bit1: a channel clipped at its dark offset
    "analog_saturated": false,           // bit2: AS7341 ASAT
    "fault": false,                      // bit3: I2C read failed — treat counts as junk
    "sat_mask": 0, "clip_mask": 0,       // bit i = channel i (F1..F8, NIR, Clear)
    "par_weight_fit": false,             // bit8: tier-2 vector is an ambit fleet fit (0 = borrowed seed)
    "tier3_stored": false                // bit9: per-device slope/intercept stored
  },
  "observations": {
    "par":          { "u": "umol.m-2.s-1", "v": 0.00 },
    "par_tier2":    { "u": "1", "v": 0 },
    "spectrum":     { "u": "count", "v": [0,0,0,0,0,0,0,0,0,0] },
    "spectrum_cal": { "u": "1", "v": [0,0,0,0,0,0,0,0,0,0] }
  }
}
```

Notes:

- `spectrum` keeps /1's meaning (unscaled ADC counts); `spectrum_cal` and
  `par_tier2` are dimensionless (UCUM `1`) until goal A / tier 2 are fitted in
  absolute units on ambit optics — the shipped vectors are miniPar seeds, which
  is exactly what `par_weight_fit: false` says. A consumer wanting one
  "is this PAR trustworthy" test requires **both** `par_weight_fit` and
  `tier3_stored`; treating an unset bit as trustworthy is the failure the
  two-zone flags word exists to prevent.
- `par_tier2` is stored so a later Li-250A comparison can rescale every past
  reading without repeating bench work.
- Gains are `as7341_gain_t` ordinals (n → 0.5·2ⁿ), not multipliers.
- Floats in `spectrum_cal`/`par_tier2` use `%.6g`; `par` keeps /1's `%.2f`.
- Fallback: an AMBIT whose cached firmware version predates 1.2.0 cannot answer
  cmd 35, so the action takes cmd 31 instead and stores `ambit.spectrum/1` for
  that channel — the schema tag, not the schedule, says which read happened.
- The `cmd_raw` column records `get_spec_raw` for replay.

## 9. Ambyte telemetry object (normative, Ambyte only)

The firmware-owned five-minute heartbeat stores exactly one
`ambyte.telemetry/1` event. It reads the onboard BME280 once and puts the
science observations and operational health under sibling keys at one
observation time. It MUST NOT also store an automatic `device.bme280` event for
that reading, and BME280 values MUST NOT be copied into any channel-specific
`ambit.trace/3` event.

```jsonc
{
  "schema": "ambyte.telemetry/1",
  "measure_id": 26338,
  "device": "28:37:2F:FF:E7:04",
  "tag": "TELEMETRY",
  "time": { "observed_utc": 1785965213985 },
  "observations": {
    "air_temperature":   { "u": "Cel", "v": 24.67 },
    "relative_humidity": { "u": "%RH", "v": 61.20 },
    "air_pressure":      { "u": "Pa",  "v": 101325.0 }
  },
  "health": {
    "connectivity": {
      "wifi": true,
      "provisioned": true,
      "publish_gate": true,
      "mqtt_reconnects": 0,
      "last_disc_reason": "",
      "conn_age_s": 86400,
      "pending": 3
    },
    "power": {
      "battery_v": 3.912,
      "input_v": 5.040,
      "system_v": 3.920,
      "input_ma": 518,
      "charge_ma": 297,
      "input_present": true,
      "charge_status": 2
    },
    "storage": {
      "db_online": true,
      "sd_free_kb": 1832448,
      "sd_skipped": 0,
      "sd_dropped": 0,
      "last_acked_id": 26335,
      "sd_io_lost": false
    },
    "runtime": {
      "uptime_s": 86400,
      "psram_free_kb": 7210,
      "psram_largest_kb": 7168,
      "psram_size_kb": 8192,
      "heap_dma_largest_kb": 32,
      "heap_int_free_kb": 121,
      "heap_int_largest_kb": 64,
      "wd_armed": true,
      "last_wd_reboot_reason": "",
      "reset_reason": "brownout",
      "boot_count": 412
    },
    "crash": { "present": false },
    "power_protect": {
      "state": "normal", "reason": "none", "since_utc": null, "forced": false,
      "persist_fault": false, "brownouts_6h": 0, "qualifying_s": 0, "probe": "off",
      "next_probe_s": null, "backoff_level": 0, "skipped": { "flash_runs": 0, "ambit_runs": 0, "ota": 0 }
    },
    "clock": { "source": "rtc", "suspect": false },
    "software": {
      "firmware": "1.6.6",
      "script_sha256": "7c222fb2927d828af22f592134e8932480637c0d2d88184a5be625042c22a6cd",
      "script_version": "1.0.0",
      "script_built_against_fw": "1.6.6",
      "script_installed_on_fw": "1.6.6",
      "script_metadata_verified": true
    },
    "attached_sensors": [
      {
        "channel": "uart_0",
        "sensor_id": "10:91:A8:4F:4F:D4",
        "firmware": "0.1.0",
        "hardware_revision": 1,
        "name": "AmbitV003",
        "cal_version": "6a4356a8"
      }
    ]
  }
}
```

`observations` and `health` are REQUIRED objects, even when empty. A failed
BME280 read produces `"observations": {}`; it does not suppress the health
snapshot or emit null-valued scalars. The seven health members shown above
other than `crash` are REQUIRED containers; their leaves are omitted when the
source is unavailable. `health.crash` (§9.5) is additive since the remote
diagnostics release and is then always present. `health.power_protect` (§9.6)
is additive since the brownout-protection release and is then always present.
This stable grouping lets the platform project environment and health views
from the same raw row, with the same `measure_id` and observation time, without
republishing or duplicating that row.

### 9.1 Top-level and observation fields

| field | req. | type / unit | meaning |
|---|---:|---|---|
| `schema` | yes | string constant | Exactly `ambyte.telemetry/1`. |
| `measure_id` | yes | integer | Ambyte event-log id; unique only within the gateway. |
| `device` | yes | string | Ambyte STA MAC, uppercase colon-separated hex. |
| `tag` | yes | string constant | Exactly `TELEMETRY`; legacy `STATUS` is not emitted for this persisted heartbeat. |
| `time.observed_utc` | yes | integer, epoch ms | Time at which the grouped snapshot is taken. The single BME280 read and health probes belong to this snapshot. |
| `observations.air_temperature` | no | scalar `{u:"Cel",v:number}` | Onboard BME280 air temperature in degrees Celsius. |
| `observations.relative_humidity` | no | scalar `{u:"%RH",v:number}` | Onboard BME280 relative humidity in percent, 0–100. |
| `observations.air_pressure` | no | scalar `{u:"Pa",v:number}` | Onboard BME280 pressure in pascals. |

Every scalar has exactly `u` and `v`; `u` is the constant shown in the table,
and `v` is a finite JSON number. Missing readings are omitted, never null. This
is deliberately the scalar counterpart of the unit-bearing series objects in
§5, not a second environment-specific schema.

### 9.2 Health fields

All sizes are KiB (1024 bytes), times are seconds, voltages are volts, and
currents are milliamperes. Unless the type says otherwise, counters are
non-negative integers.

| group | leaf | type / unit | v2 source and meaning |
|---|---|---|---|
| `connectivity` | `wifi` | boolean | `wifi`; gateway has a Wi-Fi connection. |
| | `provisioned` | boolean | `provisioned`; Wi-Fi credentials are provisioned. |
| | `publish_gate` | boolean | `publish_gate`; publication gate is open. Since the 2026-11-13 fix it is always `true` (the gate never closes on a power reading; see [power-telemetry.md](power-telemetry.md)). Earlier firmware reported `false` while it held the backlog on battery. |
| | `publish_gate_reason` | string enum | Observed power state (observability only; it never stops publishing): `starting` (no charger read yet), `external_power` (valid read, input present), `on_battery` (valid read without input, or live status `no_input`), `power_unverified` (stale, implausible or unreadable charger), `no_charger`. Additive since the 2026-11-13 fix; unknown future values are preserved. |
| | `mqtt_reconnects` | integer | `mqtt_reconnects`; MQTT connection count for this boot. |
| | `last_disc_reason` | string | `last_disc_reason`; most recent Wi-Fi/MQTT disconnect reason, empty when none is known. |
| | `conn_age_s` | integer, s | `conn_age_s`; current MQTT connection age, `-1` when unavailable. |
| | `pending` | integer | `pending`; persisted events awaiting acknowledgement. |
| `power` | `valid` | boolean | The charger reader accepted the ADC frame as plausible; this does not prove that its ADC values changed or are fresh. When `false` the numeric leaves are omitted, never zero-filled. Present whenever a charger is fitted (additive, 2026-11-13). |
| | `reason` | string enum | Read verdict: `ok`, `no_input` (live status says no external input; the charger ADC does not run then, so no voltages), `adc_timeout`, `implausible` (e.g. all-zero, or charge current while not charging: a stale frame), `i2c_error`, `unavailable`. |
| | `status_reg` | integer 0–255 | Raw MP2731 REG0C (VIN_STAT, CHG_STAT, …), also on rejected frames; omitted after a bus error. |
| | `fault_reg` | integer 0–255 | Raw MP2731 REG0D (watchdog, input, thermal, NTC faults), same rules as `status_reg`. |
| | `battery_v` | number, V | Charger battery voltage. |
| | `input_v` | number, V | Charger input voltage. |
| | `system_v` | number, V | Charger system-rail voltage. |
| | `input_ma` | integer, mA | Charger input current. |
| | `charge_ma` | integer, mA | Battery charge current. |
| | `input_present` | boolean | External input-power detection. |
| | `charge_status` | integer | Raw MP2731 charge-state enum; preserve 0–3 without reinterpretation. |
| | `charger` | object, optional | Read-only REG00–REG17 scan, NTC ratio, protection/limiting flags and per-boot sampled history; [charger-diagnostics.md](charger-diagnostics.md) defines units and missing-data rules. ADC freshness remains unverified. Additive: `charger.redetect` (automatic re-detection state and per-boot counters, see [charger-redetect.md](charger-redetect.md)); dropped, never truncated, when the object would not fit. |
| `measurements` | `stored` | integer | Observation records committed since boot; excludes heartbeat, identity, logs and replay. |
| | `store_failures` | integer | Failed observation-store attempts since boot; retries count as separate attempts. |
| | `sensor_command_failures` | integer | Failed attempted BME280 reads and AMBIT measurement/temperature/spectrum/trigger/fetch commands since boot. A poll timeout, power-shed run or busy admission does not increment it. These are command attempts, not a count of unique lost measurements. |
| `storage` | `db_online` | boolean | Event log is available. |
| | `sd_free_kb` | integer, KiB | Free SD-card space. |
| | `sd_skipped` | integer | Records skipped as unreadable. |
| | `sd_dropped` | integer | Records dropped by persistence. |
| | `last_acked_id` | integer | Highest event id durably acknowledged. |
| | `sd_io_lost` | boolean | SD I/O-loss latch is set. |
| `runtime` | `uptime_s` | integer, s | Monotonic uptime. |
| | `psram_free_kb` | integer, KiB | Free PSRAM. |
| | `psram_largest_kb` | integer, KiB | Largest free PSRAM block. |
| | `psram_size_kb` | integer, KiB | Total PSRAM. |
| | `heap_dma_largest_kb` | integer, KiB | Largest DMA-capable heap block. |
| | `heap_int_free_kb` | integer, KiB | Free internal heap. |
| | `heap_int_largest_kb` | integer, KiB | Largest free internal-heap block. |
| | `wd_armed` | boolean | Connectivity watchdog is armed. |
| | `last_wd_reboot_reason` | string | Persisted watchdog reboot reason, empty when none is known. |
| | `reset_reason` | string enum | Why THIS boot started (`esp_reset_reason()`): `poweron`, `brownout`, `panic`, `int_wdt`, `task_wdt`, `other_wdt`, `sw`, `deepsleep`, `ext`, `sdio`, `usb`, `jtag`, `efuse`, `pwr_glitch`, `cpu_lockup`, `unknown`. Additive (remote diagnostics); unknown future values are preserved. |
| | `boot_count` | integer | NVS boot counter, incremented once per boot; `0` = counter unavailable (NVS error). Additive. |
| `crash` | see §9.5 | object | Summary of the stored coredump. Additive. |
| `clock` | `source` | string enum | `clock_src`; `rtc`, `hwm` (persisted high-water mark), or `sntp`. Unknown future values are preserved. |
| | `suspect` | boolean | `clock_suspect`; wall clock may be wrong. True for the whole boot when the boot clock was a guess (no RTC or I2C bus, RTC calendar invalid, paused at boot or behind `flash_time`, OSF/read disagreement, or the high-water floor adopted), or when the persisted latch (NVS `time_trust/unverified`) was set, or could not be read, at boot. SNTP or an operator set during the boot does not reset it. The latch is cleared by a verified SNTP write-back to the RTC or a verified operator set, and set by an RTC write that does not verify; both changes show from the next boot. See [clock-trust.md](clock-trust.md). |
| `software` | `firmware` | string | `app_version`; running Ambyte firmware version. |
| | `script_sha256` | 64-char lowercase hex string | Digest of the active schedule file. |
| | `script_version` | string | Independently released schedule version. |
| | `script_built_against_fw` | string | Firmware version targeted by that schedule release. |
| | `script_installed_on_fw` | string | Firmware version running when the schedule release was installed. |
| | `script_metadata_verified` | boolean | Release metadata digest matches the active schedule file. |

### 9.3 Numeric encoding (normative)

The serialized precision from v2 remains part of the compatibility contract:

- `observations.air_temperature.v` and
  `observations.relative_humidity.v` use exactly two fractional digits
  (`24.67`, `61.20`); `observations.air_pressure.v` uses exactly one
  (`101325.0`).
- `health.power.battery_v`, `input_v`, and `system_v` use exactly three
  fractional digits (`3.912`, `5.040`).
- Currents, sizes, counters, ids, uptime, and hardware revisions serialize as
  base-10 integers. Other floating calibration values follow §10, not this
  telemetry rule.
- Producers use plain finite decimal JSON numbers only: no exponent notation,
  `NaN`, or infinity. They omit unavailable values rather than serializing
  null. A v2 compat projection MUST produce the same precision from the source
  values so v2 and new-schema fixtures compare deterministically.

`health.attached_sensors` is an array of lightweight, cache-only
last-identified references; it MUST NOT contain calibration coefficients. Each
entry has required `channel` (`uart_0` through `uart_3`) and required
`sensor_id` (AMBIT MAC). `firmware`, `hardware_revision`, `name`, and the
eight-lowercase-hex-digit `cal_version` are optional cached references. At most
one entry exists per channel. The heartbeat MUST use only identity already in
the channel cache: it MUST NOT initiate UART I/O, ping a sensor, or contend
with a measurement run to populate or validate this array. Omission of a
channel means no cached identity/no claim and must not be interpreted as live
absence. Any future liveness field is optional and may be populated only from
state learned outside the heartbeat, without heartbeat-initiated UART I/O.

### 9.4 Emission rules and explicit BME280 reads

- The configured heartbeat period defaults to 300 s. Each due heartbeat stores
  exactly one `ambyte.telemetry/1` event, whether the BME280 read succeeds or
  fails. It never stores a companion environment event.
- An explicit read-only BME280 operation stores nothing. The `record_env` CLI
  stores one intentional extra `ambyte.telemetry/1` event with all three BME280
  scalars and the complete required health shape (unsampled object groups are
  `{}` and `attached_sensors` is `[]`). It does not use a MEASUREMENT-only
  shape or create a parallel schema.
- An explicit stored BME280 snapshot gets its own `measure_id` and
  `time.observed_utc`; it is not folded into the preceding/following heartbeat.
- At every path, the gateway BME280 is gateway-level context only. Its values
  are never copied into `ambit.trace/3.series`, once per attached channel, or
  into `ambit.device/1`.

### 9.5 `health.crash` (additive, remote diagnostics)

Summary of the coredump partition, read and CRC-verified once per boot and
cached. The partition is never erased by the firmware, so the same dump is
reported on every boot until the next panic overwrites it. Compare
`first_seen_boot` with `health.runtime.boot_count` to tell a new crash from an
old one. See [remote-diagnostics.md](remote-diagnostics.md) §B.

```jsonc
"crash": { "present": false }                       // blank partition
"crash": {                                           // verified dump
  "present": true, "id": "0000c4f2a1b2c3d4", "first_seen_boot": 409,
  "app_elf_sha256": "9f2c1e0a7b3d5e61", "task": "mqtt_task",
  "pc": "0x4201a3f4", "exc_cause": 28, "exc_vaddr": "0x00000010",
  "backtrace": ["0x4201a3f1", "0x42019b2e", "0x4037c5d2"], "bt_corrupted": false
}
"crash": {                                           // present but unreadable
  "present": true, "id": "0000c4f2deadbeef", "first_seen_boot": 409,
  "error": "ESP_ERR_INVALID_CRC"
}
```

| leaf | type | meaning |
|---|---|---|
| `present` | boolean | The partition holds a dump (verified or not). |
| `error` | string | Present when the dump or partition could not be read/verified (`ESP_ERR_INVALID_CRC`, `invalid_size`, `no_partition`, …). The summary leaves are then absent. With `present:false` it explains why absence could not be checked. |
| `id` | 16-hex string | Stable identity of the dump: image size (upper 8 hex) and the CRC32 IDF stored over the image (lower 8 hex). A size word out of range gets `ffffffff` + a CRC32 of the whole partition instead. A string, not a number (u64). |
| `first_seen_boot` | integer | `boot_count` on which this `id` was first seen (persisted in NVS). |
| `app_elf_sha256` | 16-hex string | Prefix of the crashing image's ELF SHA-256: pick the matching `firmware.elf` for `addr2line`. |
| `task` | string | FreeRTOS task that crashed. |
| `pc`, `exc_vaddr` | `0x%08x` string | Program counter and Xtensa EXCVADDR. |
| `exc_cause` | integer | Xtensa EXCCAUSE (28 LoadProhibited, 29 StoreProhibited, 0 IllegalInstruction, …). |
| `backtrace` | array of `0x%08x` strings | Up to 16 return addresses, innermost first. |
| `bt_corrupted` | boolean | IDF flagged the backtrace as corrupted. |

### 9.6 `health.power_protect` (additive, brownout protection)

The brownout protection state ([power-protect.md](power-protect.md)), rendered
from RAM on every heartbeat (never an NVS access).

```jsonc
"power_protect": {
  "state": "no_flash", "reason": "brownout", "since_utc": 1763152200, "forced": false,
  "persist_fault": false, "brownouts_6h": 1, "qualifying_s": 840, "probe": "waiting",
  "next_probe_s": 12960, "backoff_level": 0, "skipped": { "flash_runs": 3, "ambit_runs": 0, "ota": 1 }
}
```

| leaf | type | meaning |
|---|---|---|
| `state` | string enum | `normal`, `no_flash` (actinic-bearing AMBIT work, AMBIT flashing and every OTA shed), `hold` (every `ambit/` action shed as well). |
| `reason` | string enum | Why the current state was entered: `none` (never protected, or the persisted state was unreadable), `brownout`, `repeat_brownout` (a second brownout linked to the previous one), `low_voltage` (fresh read with input: `system_v` below 3.30 V or `battery_v` in (0, 3.40 V); `battery_v` 0 alone never triggers), `forced`, `power_recovered` (30 min of qualifying external power accumulated within 12 h; with `battery_v` 0 the rail must meet the 3.70 V battery threshold), `cleared`, `state_unreadable` (the persisted state existed but could not be read: started protected), `brownout_unordered` (a further brownout that neither a valid clock nor the boot counter could order: escalated to `hold`), `probe` (battery-only probe: one level down on probation, `hold` → `no_flash` or `no_flash` → `normal`), `probe_failed` (a brownout, power-on or power glitch on probation, → `hold`; or a fresh read below the entry thresholds, back to the level the probe left), `state_missing` (NVS has the module's epoch but no record: the state was lost; started at `no_flash`), `identity_unverified` (the NVS epoch exists but cannot be read: failed closed to at least `no_flash`, nothing written, no relaxation until it reads). Unknown future values are preserved. |
| `since_utc` | integer or null | UTC seconds when `state` was entered; `null` when the clock was not valid then (`clock.source` `hwm`, or a suspect RTC). |
| `forced` | boolean | An operator `force`; never auto-exits, only `clear` ends it. |
| `persist_fault` | boolean | The stored copy is not trustworthy: it was unreadable at boot (then `reason: state_unreadable`), the last write failed (a relaxation then did not happen; a protective record holds in RAM and the RTC mirror), or the record came from that mirror after a reset and is not yet on NVS. Cleared by the next successful write. |
| `brownouts_6h` | integer | Recorded brownouts in the last 6 h: by UTC when both clocks are valid; else, with boot counts known, the run of consecutive brownout boots ending at this boot; an entry neither can date counts (conservative) until `clear`. |
| `qualifying_s` | integer | Qualifying external-power evidence collected inside the 12-h horizon (RAM, restarts at boot); 30 min (1800) exits. 0 in `normal` and in a forced state. |
| `probe` | string enum | Battery-only probe: `off` (`normal` not on probation, or a forced state), `waiting` (counting the quiet period), `probation` (a probe step is on its 24-h probation), `exhausted` (6 failed probes: only a qualifying exit or `clear` ends it), `no_monitor` (no charger read answered this boot: no probe, fail-closed). Unknown future values are preserved. |
| `next_probe_s` | integer or null | While `waiting`: seconds until the probe (the quiet period 6/12/24 h by backoff level, a fresh low read restarting it even across a reboot, collected evidence holding it off until it expires, an hour after a probe step NVS refused). `null` otherwise. |
| `backoff_level` | integer 0–6 | Failed probes since the last qualifying exit or `clear`; the quiet period is 6 h · 2^min(level, 2). Persisted. |
| `skipped.flash_runs` | integer | Schedule runs skipped since this boot because they carried actinic/flash work. |
| `skipped.ambit_runs` | integer | Schedule runs skipped since this boot by `hold` only (no actinic content). |
| `skipped.ota` | integer | Refused Ambyte OTA, AMBIT OTA, `ambit_flash` and AMBIT boot-sync flashing since this boot. |

The counters and `qualifying_s` are per boot (RAM). The state, reason,
`since_utc`, `forced`, the brownout history, the probation and
`backoff_level` persist in NVS and survive reboots. A transition is also
reported as one `ambyte.log/1` line: `power_protect: <from> -> <to> reason=<reason>`;
a passed probation as `power_protect: <state> probation passed reason=probe_passed backoff_level=<n>`.
The four recovery leaves are additive since the solar-recovery release.

## 10. Attached AMBIT device object (normative, Ambyte only)

Identity and full calibration are slowly changing inventory, not heartbeat
telemetry. They are stored as a separate event:

```jsonc
{
  "schema": "ambit.device/1",
  "measure_id": 26339,
  "channel": "uart_0",
  "device": "AmbitV003",
  "tag": "DEVICE_INFO",
  "time": { "observed_utc": 1785965214102 },
  "identity": {
    "sensor_id": "10:91:A8:4F:4F:D4",
    "name": "AmbitV003",
    "firmware": "0.1.0",
    "hardware_revision": 1,
    "cal_version": "6a4356a8"
  },
  "calibration": {
    "mlx_coef": [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14],
    "adpd": [100, 101, 102, 103, 104, 105],
    "temp_offset": 0.0000,
    "temp_slope": 1.0000,
    "actinic_coef": 0.012345,
    "spec_coef": 1.000000,
    "act": [12, 24, 36, 48, 60],
    "mlx_emissivity": 0.9800,
    "sun_coef": 1.000000,
    "tick_factor": 0.854000
  }
}
```

| field | req. | type / unit | meaning |
|---|---:|---|---|
| `schema` | yes | string constant | Exactly `ambit.device/1`. |
| `measure_id` | yes | integer | Ambyte event-log id. |
| `channel` | yes | string | Port at observation time, `uart_0` through `uart_3`; location is not identity. |
| `device` | yes | string | AMBIT `ambit_name`; `ambit` only when a legacy normalized row has no name. |
| `tag` | yes | string constant | Exactly `DEVICE_INFO`. |
| `time.observed_utc` | yes | integer, epoch ms | Successful identity/calibration read time. |
| `identity.sensor_id` | yes | string | AMBIT efuse MAC, uppercase colon-separated hex. |
| `identity.name` | yes | string | `ambit_name` stored in calibration. |
| `identity.firmware` | yes | string | AMBIT `major.minor.batch` firmware version. |
| `identity.hardware_revision` | no | integer | AMBIT hardware revision; omit zero from pre-revision firmware. |
| `identity.cal_version` | yes | string | CRC32 of the exact calibration struct, rendered as eight lowercase hex digits. |
| `calibration.mlx_coef` | yes | array[14] integer | Raw MLX90632 calibration coefficients, in firmware struct order. |
| `calibration.adpd` | yes | array[6] integer | Raw ADPD calibration coefficients, in firmware struct order. |
| `calibration.temp_offset` | yes | number, Cel | Leaf-temperature offset. |
| `calibration.temp_slope` | yes | number, 1 | Leaf-temperature scale factor. |
| `calibration.actinic_coef` | yes | number, DAC count / (µmol m⁻² s⁻¹) | PAR-to-actinic-DAC coefficient. |
| `calibration.spec_coef` | yes | number, 1 | Spectral calibration coefficient. |
| `calibration.act` | yes | array[5] integer, DAC count | Calibrated actinic values for nominal PAR 50, 100, 150, 200, 250, in that order. |
| `calibration.mlx_emissivity` | yes | number, 1 | MLX object emissivity. |
| `calibration.sun_coef` | yes | number, 1 | Sun-channel scale coefficient. |
| `calibration.tick_factor` | yes | finite number, 1 | Dimensionless point-period scale used by `ambit.trace/3` (§6), strictly greater than 0 and no greater than 100. A complete calibration outside that sanity bound is not announced or persisted as a stable tuple. |

The stable identity/change tuple is
(`identity.sensor_id`, `identity.firmware`, `identity.cal_version`). The
producer persists this tuple across transient UART disconnects. It emits one
`ambit.device/1` after first complete discovery and another only when that
tuple changes. Reconnect, channel movement, or a repeated identical cmd-33
read does not by itself emit an event. A sensor replacement changes
`sensor_id`; a firmware update changes `firmware`; any byte-level calibration
change (including `name`) changes `cal_version`. The new event always carries
the complete `identity` and `calibration` objects; producers MUST NOT emit a
partial calibration announcement. `ambit.trace/3` references the announcement
with stable `sensor_id` + `protocol.cal_version` and, when hosted by an Ambyte,
the current `channel`; the human `device` name is descriptive only. A trace
never repeats the full calibration.

## 11. v2 STATUS, BME280, and DEVICE_INFO normalization

Normalization is one input persisted row to one canonical object. It does not
merge adjacent rows, synthesize a second raw row, or copy gateway observations
into AMBIT traces. The normalized row retains the input row's `measure_id` and
event time. A pipeline may expose environment and health projections from one
normalized telemetry row, but both projections point back to that same row.

### 11.1 v2 STATUS → `ambyte.telemetry/1`

Recognize a v2 STATUS sample by transport tag `STATUS` or legacy
`sensor:"status"`. Set the v3 constants and envelope-derived fields as follows:

| target | v2 source / rule |
|---|---|
| `schema` | constant `ambyte.telemetry/1` |
| `measure_id` | `measure_id` |
| `device` | sample `device` when it is a MAC; otherwise outer `device_id` |
| `tag` | constant `TELEMETRY` |
| `time.observed_utc` | `startTicks_UTC`, else `startTicks`; if neither exists, parse outer `timestamp` as epoch ms |
| `observations.air_temperature` | `data.temperature` → `{u:"Cel",v:...}` |
| `observations.relative_humidity` | `data.humidity` → `{u:"%RH",v:...}` |
| `observations.air_pressure` | `data.pressure` → `{u:"Pa",v:...}` |

Map each health leaf from the same-named v2 `metadata` key into the group in
§9.2, except `app_version` → `health.software.firmware`, `clock_src` →
`health.clock.source`, and `clock_suspect` → `health.clock.suspect`. Some
older STATUS producers placed health keys in `data` and emitted null
`metadata`; for every health leaf, fall back to the same-named `data` key when
the metadata key is absent. If both are present, `metadata` wins. The three
BME280 keys are observations only and are never copied into health.

For each zero-based `N` where `ambitN_id` exists, make one attached-sensor
entry: `channel = "uart_N"`, `sensor_id = ambitN_id`, `firmware = ambitN_fw`,
`hardware_revision = ambitN_hw` (omit zero), `name = ambitN_name`, and
`cal_version = ambitN_cal`. Omit absent optional leaves and do not create
entries for an `N` without `ambitN_id`. The compat view does not infer
liveness from the existence of cached v2 identity. Normalize `cal_version` per
§11.3.

### 11.2 v2 standalone `device.bme280` → `ambyte.telemetry/1`

Recognize the row by `cmd_raw:"device.bme280"` (or the equivalent retained
command column). Map `measure_id`, `device`, time, and the three `data` values
exactly as in §11.1; use outer `device_id` when sample `device` is null. Emit
the six health object groups as `{}` and `attached_sensors` as `[]`. This
normalized row represents the intentional BME280 snapshot itself and remains
separate from any STATUS row.

### 11.3 v2 DEVICE_INFO → `ambit.device/1`

Recognize the row by transport tag `DEVICE_INFO` or `cmd_raw:"get_info"`.

| target | v2 source / rule |
|---|---|
| `schema` | constant `ambit.device/1` |
| `measure_id` | `measure_id` |
| `channel` | sample `channel` |
| `device` | sample `device`, else `ambit` |
| `tag` | constant `DEVICE_INFO` |
| `time.observed_utc` | `startTicks_UTC`, else `startTicks`; if neither exists, parse outer `timestamp` as epoch ms |
| `identity.sensor_id` | `data.device_id` |
| `identity.name` | sample `device`, else `ambit` |
| `identity.firmware` | `data.fw` |
| `identity.hardware_revision` | sample metadata `hw_rev` when present and nonzero; legacy rows normally omit it |
| `identity.cal_version` | `data.cal_version` normalized below |
| `calibration.*` | same-named `data` field for every calibration leaf in §10 |

For `cal_version`, preserve an eight-digit hex string after lowercasing; convert
a numeric unsigned CRC32 to lower-case base-16, left-padded to eight digits.
The same rule applies to v2 STATUS attached-sensor references. A legacy
DEVICE_INFO row without the complete calibration remains queryable as legacy
inventory but cannot be represented as a conforming `ambit.device/1` object;
the compat view MUST flag or exclude it rather than invent coefficients.

## 12. Persisted experiment events vs command status

The three schemas in this document describe records stored in the append log
and published on the experiment data-ingest topic. OTA and schedule
updates, remote command acknowledgements, progress, failures, and terminal
results use the separate command **status topic**. Those replies are not
`ambyte.telemetry/1`, not `ambit.device/1`, do not enter the experiment event
log merely because they contain device state, and are outside this contract.

## 13. Topic

The lean ingest topic
(`experiment/data_ingest/v1/{experimentId}/{sensorType}/{sensorVersion}/{sensorId}`)
is the canonical channel since openJII `e38cdd45b` (merged 2026-08-12): it
carries **no protocol segment** — protocol attribution on that topic comes
exclusively from `protocol.id` (§3). The firmware publishes measurements to the
provisioned `topic_root` verbatim; the historical hardcoded `/1234` protocolId
suffix (which put every publish on the now-transitional legacy 8-segment
channel with a fabricated id) is removed.

## 14. Size budget

The accepted production reference is the type-2 59-point run (four count
series, no 730-nm reflection arrays), using the fields the v2 producer actually
emits and no unavailable `protocol.id`. For identical values and compact
serialization, the raw inner wire strings are 1,655 B (v2) and 1,865 B (v3),
a 210-B increase (+12.69%). Complete MQTT envelopes with identical gateway
identity fields are 1,866 B and 2,076 B, also a 210-B increase (+11.25%). Production v3
is accepted when this full-envelope growth remains ≤ 13%; the executable
production-builder fixture locks both exact sizes and that bound.

The increase is required schema/identity, protocol/time, and self-describing
series naming/unit/time-model overhead. gzip of `sample`
(`_sample_encoding: "gzip+base64"`, already supported by the pipeline) is the
headroom lever and is implemented as an opt-in transport switch (§14a); it is
not part of the v3 payload schema itself.

## 14a. Transport gzip (opt-in, default off)

The publisher can gzip the v3 `sample` before the envelope is built. The
switch is the NVS-backed config key `publish_gzip` (`cfg set publish_gzip 1`,
read per publish, no reboot needed) and it **defaults to off**: fleets publish
plain v3 JSON until the OpenJII ingest confirms gzip support for this producer,
then the flag flips without a firmware change.

With the flag on, a canonical v3 event publishes as:

```json
{
  "sample": "<base64(gzip("[<canonical v3 object>]"))>",
  "_sample_encoding": "gzip+base64",
  "timestamp": "…", "device_id": "…", "device_name": "…",
  "device_version": "…", "device_firmware": "…"
}
```

Contract points:

- The compressed text is exactly the plain envelope's `sample` array
  (`[<object>]`), so Silver's existing `decompress_sample_value`
  (`gzip.decompress(base64.b64decode(sample))`) restores one identical shape
  for both transport modes. Only `sample`/`_sample_encoding` differ; the outer
  envelope stays plain JSON for broker routing and raw storage.
- Fail-open to plain: any compression failure (allocation, compressor error)
  or a not-strictly-smaller result publishes the ordinary plain v3 envelope.
  Enabling the flag can therefore never lose, delay, or grow a measurement.
- Scope: canonical v3 families only. The frozen v2 backlog/fallback path and
  the on-disk event_log record never compress; the flag changes transport
  encoding, not storage.
- Mechanism: RFC 1952 gzip (header `1f 8b 08 00 … ff`, CRC-32 + ISIZE trailer)
  around a raw-DEFLATE body from the ESP32-S3 ROM tdefl compressor (128
  probes ≈ zlib level 6 — the benchmarked setting: the 60-point compact v3
  fixture measured 1,707 B plain vs 920 B gzip+base64). Framing, CRC-32, and
  base64 live in the host-tested domain module `payload_gzip.c`; the publish
  cap, heap gate, and MQTT window all account the real compressed envelope.

Caps that bound the design: `AMBIT_RUN_PAYLOAD_CAP` 63,000 B (62,999 payload
bytes), `AMBYTE_PUBLISH_MAX_BYTES` ≈ 68 KiB (build cap), and the 128 KiB AWS IoT
hard limit. The smaller run cap reserves room for the unchanged v2 fallback's
bounded 1,536-B metadata plus the full command and event-log framing, so an
ordinary v3 representability failure cannot make the completed measurement
unstorable. `protocol.cmd` (≤ ~522 B) stays in the record's command column.

## 15. Decision log

| date | decision |
|---|---|
| 2026-08-10 | Series names are spelled-out (`fluo_630_signal`, …, table §5); no terse+`long_name` variant. |
| 2026-08-10 | `protocol.name` stays free-form; optional `protocol.id` joins the openJII `protocols` table and is the sole protocol attribution on the lean ingest topic. |
| 2026-08-10 | `v` int replaced by self-identifying `schema` string; dual-read keyed on its presence. |
| 2026-08-10 | Raw `timing` dropped from the payload; sensor duration surfaces as `time.duration_ms`. `timestamp_local` and `published` dropped as derivable/observable. |
| 2026-08-10 | Time encodings are exactly two: explicit `t`, or regular (`t0`,`dt`). A piecewise per-segment descriptor (`seg`) was considered and rejected — mixed-frequency multi-segment runs emit explicit `t` instead, keeping every consumer two-form. |
| 2026-08-10 | The `count` saturation clamp (65535) and the number-formatting rules (§5) are contract requirements on producers, not wire artifacts. |
| 2026-08-10 | `t_est` estimator formula (§6) is normative so the firmware fallback and the SQL compat view agree. |
| 2026-08-10 | One periodic raw `ambyte.telemetry/1` row owns sibling environment observations and grouped health; an explicit stored BME280 read uses the same schema, and gateway environment is never copied into AMBIT traces. |
| 2026-08-10 | Full `ambit.device/1` inventory is keyed for change detection by sensor id, firmware, and calibration CRC; reconnect alone does not announce it again. |
| 2026-08-10 | `ambit.trace/3.sensor_id` is the stable inventory join key; heartbeat attached-sensor references are cache-only and carry no required live-presence state. |
| 2026-08-10 | The production type-2 59-point full-envelope size gate is ≤ 13%; measured raw-wire v2→v3 growth is 1,866→2,076 B (+11.25%). gzip remains deferred. |
| 2026-08-10 | New firmware's lossless v2 trace fallback and the existing `ambit.spec`, `ambit.temp`, and `db.store_event` v2 families are permanent; platform dual-read support has no retirement date. |
| 2026-08-12 | Transport gzip of the v3 `sample` (`_sample_encoding: "gzip+base64"`, §14a) ships behind the NVS flag `publish_gzip`, default OFF, fail-open to plain JSON; the compressed text is byte-identical to the plain `sample` array so Silver's existing decoder needs no change. Chosen over SenML JSON/CBOR after exact same-trace benchmarks (920 B vs 1,740/1,900 B gzipped). |
| 2026-08-12 | Measurements publish on the lean 7-segment topic (`topic_root` verbatim, §13), complying with openJII `e38cdd45b`; the hardcoded `/1234` legacy protocolId suffix is removed. Attribution is payload-only (`protocol.id`). |
| 2026-11-20 | Brownout protection recovers on solar and on battery: `health.power_protect` and the `power_protect_result` reply add `qualifying_s`, `probe`, `next_probe_s`, `backoff_level`; reasons add `probe` and `probe_failed`; `exit_in_s` now means qualifying seconds still needed (accumulated within 12 h, no longer one continuous window). The pong is unchanged. |
| 2026-11-15 | Brownout protection: `health.power_protect` (§9.6) and `pong.power_protect` are additive; the operator command is `power_protect` (§19). A protected unit refuses an Ambyte OTA as `ota_status` `dropped` / `power_protect` (a retry candidate, the Jobs execution stays QUEUED) and AMBIT OTA / `ambit_flash` as `failed` / `power_protect`. Skip counters are per boot so a heartbeat never writes NVS. |
| 2026-11-14 | Remote diagnostics: `health.runtime.reset_reason` + `boot_count` and `health.crash` are additive telemetry fields; captured `ESP_LOGE` lines become a separate persisted family `ambyte.log/1` (tag `LOG`) on the normal QoS1 path rather than a field of the heartbeat, so a log burst never grows or delays the health row. `log_read` data is base64 (bounded 4/3 growth) rather than escaped text (up to 6×). |

## 16. On-disk record

The event_log v2 tab-separated record format is unchanged by this contract;
whether the stored `metadata`/`payload` columns move to the v3 field names is
an implementation decision of the builder change (documented in
[components/event_log/include/event_log.h](../components/event_log/include/event_log.h)
when it lands).

## 17. Ambyte log object `ambyte.log/1` (Ambyte only, remote diagnostics)

Captured `ESP_LOGE` lines, batched into ordinary event-log records (envelope
tag `LOG`) and delivered on the normal at-least-once QoS1 path. At most one
record per 60 s; each record is under 4 KiB. Mechanism and rate limits:
[remote-diagnostics.md](remote-diagnostics.md) §C.

```jsonc
{
  "schema": "ambyte.log/1",
  "measure_id": 51234,
  "device": "28:37:2F:FF:E7:04",
  "tag": "LOG",
  "time": { "observed_utc": 1794650161000 },
  "boot_count": 412,
  "lines": [
    { "uptime_ms": 2114, "utc_ms": null, "level": "E", "tag": "APP_MAIN",
      "msg": "SD card init failed: ESP_ERR_TIMEOUT", "repeat": 1 },
    { "uptime_ms": 61876, "utc_ms": 1794650122876, "level": "E", "tag": "uart_sensors",
      "msg": "ch2: ping timeout", "repeat": 14 }
  ],
  "dropped": 0,
  "rate_limited": 3,
  "unsupported_fmt": 0
}
```

| field | type | meaning |
|---|---|---|
| `schema`, `measure_id`, `device`, `tag`, `time.observed_utc` | | As `ambyte.telemetry/1` (§9.1); `tag` is exactly `LOG`; `observed_utc` is when the record was built. |
| `boot_count` | integer | The boot the `uptime_ms` values belong to (`0` = unknown). |
| `lines[].uptime_ms` | integer, ms | Monotonic uptime of the first occurrence. |
| `lines[].utc_ms` | integer epoch ms or `null` | Wall-clock time, back-computed from the drain-time clock; `null` for lines captured before the clock was first known valid (RTC/SNTP). |
| `lines[].level` | string | `E` (only errors are captured). |
| `lines[].tag` | string | ESP-IDF log tag (≤ 23 bytes); empty when the line had no IDF prefix. |
| `lines[].msg` | string | Formatted message, ≤ 160 bytes, valid UTF-8 (invalid bytes become U+FFFD). |
| `lines[].repeat` | integer ≥ 1 | Identical consecutive occurrences coalesced into this line. |
| `dropped` | integer | Occurrences lost since the previous record: ring full, ISR context, recursion, too many concurrent loggers. |
| `rate_limited` | integer | Occurrences refused by the token buckets since the previous record. |
| `unsupported_fmt` | integer | Lines since the previous record whose format used a conversion the allocation-free formatter does not render (`%a`, `%n`, wide `%lc/%ls`, unknown); the message shows a marker such as `<%a>`. |

Every captured occurrence is counted exactly once: in one line's `repeat`, or
in `dropped` / `rate_limited` of exactly one record.

## 18. Remote diagnostics commands (status topic)

Command replies, not persisted events (§12). Publish on the device's command
topic, QoS 1, not retained, with a unique `id`. Details:
[remote-diagnostics.md](remote-diagnostics.md) §D.

```jsonc
// request → reply
{"type":"log_list","id":"r1"}
{"type":"log_list_result","id":"r1","ok":true,"detail":"ok","dir":"/sdcard/logs","gen":"412.9c41e07a.3.18",
 "files":[{"name":"ambyte.1.log","size":1048570},{"name":"ambyte.log","size":20311}],"omitted":0}

{"type":"log_read","id":"r2","name":"ambyte.log","offset":-4096,"length":4096}
{"type":"log_read_result","id":"r2","ok":true,"detail":"ok","name":"ambyte.log","gen":"412.9c41e07a.3.18","size":20311,
 "offset":16215,"length":4096,"eof":true,"encoding":"base64","data":"MjAyNi0xMS0xNCAw…"}
```

- `name`: plain basename found in the log directory; 1–64 chars of
  `[A-Za-z0-9._-]`, no leading `.`, no `..`.
- `offset`: integer; `< 0` counts from the end (clamped to 0). `length`:
  integer 1–8192 (larger is clamped), default 4096. The reply's `offset` is the
  resolved absolute offset and `length` the bytes returned; `eof` is true when
  `offset + length >= size`.
- `data`: standard padded base64 of the raw bytes.
- `gen`: `"<boot_count>.<boot nonce, 8 hex>.<SD mount generation>.<sd_logger rotation seq>"`,
  present on every success and on refusals made after the card was checked.
  The nonce is random per boot, so `gen` never repeats across reboots, even
  when `boot_count` is 0 (NVS unavailable).
  It changes on a log rotation (rename), a remount or card swap, and a reboot,
  but not when `ambyte.log` is appended to. Send the first chunk's `gen` as
  `expect_gen` on later chunks; a mismatch is refused with `file_rotated`. A
  rename during one read also refuses with `file_rotated`, and the bytes are
  discarded.
- An `ok:true` reply is always complete. If memory runs out while building it,
  the whole reply becomes `no_mem`.
- `ok:false` details: `invalid_id`, `invalid_name`, `invalid_offset`,
  `invalid_length`, `invalid_expect_gen`, `busy` (another log op in flight, or a QoS 1 duplicate),
  `queue_unavailable`, `maintenance_active`, `sd_parked`, `sd_absent`,
  `sd_io_lost`, `sd_busy` (unmount pending), `dir_unavailable`, `not_found`,
  `open_failed`, `not_a_file`, `stat_failed`, `seek_failed`, `read_failed`,
  `short_read` (the file shrank between `fstat` and `fread`),
  `offset_past_eof` (with `size`), `file_rotated` (with the current `gen`),
  `rotation_in_progress`, `no_mem`.

## 19. Brownout protection command (status topic)

Command replies, not persisted events (§12). Publish on the device's command
topic, QoS 1, **not retained** (a retained `force` would come back after every
`clear`), with a unique `id`. Details: [power-protect.md](power-protect.md) §D.

```jsonc
{"type":"power_protect","id":"r1","action":"status"}
{"type":"power_protect","id":"r2","action":"force","state":"hold"}   // or "no_flash"
{"type":"power_protect","id":"r3","action":"clear"}
// reply
{"type":"power_protect_result","id":"r2","ok":true,"action":"force","detail":"applied",
 "state":"hold","reason":"forced","forced":true,"persist_fault":false,"since_utc":1763152200,"brownouts_6h":0,
 "exit_in_s":null,"qualifying_s":0,"probe":"off","next_probe_s":null,"backoff_level":0,
 "skipped":{"flash_runs":0,"ambit_runs":0,"ota":0}}
```

- `status` is read-only (`detail` `ok`). `clear` (`cleared`) returns to
  `normal` and wipes the brownout history, the forced flag, any probation and
  the backoff level. `force` (`applied`) sets a forced `no_flash` or `hold`
  that never auto-exits or probes (and ends a probation).
- Every reply carries the state after the action: the §9.6 leaves plus
  `exit_in_s`, the qualifying seconds still needed to exit (`null` when none
  has been collected).
- An `ok:true` reply is always complete; an allocation failure turns it into
  `no_mem`.
- `ok:false` details: `invalid_id`, `invalid_action`, `invalid_state` (missing
  or not `no_flash`/`hold` with `force`; present with `status`/`clear`),
  `busy` (another power_protect op in flight, or a QoS 1 duplicate),
  `queue_unavailable`, `maintenance_active` (`clear`/`force` while another
  maintenance op holds the lock), `persist_failed` (the NVS write failed: a
  `clear` or force down was NOT applied, the reply carries the unchanged
  state, and a protective fence on NVS keeps it from winning later; a write
  NVS reported as failed but which reads back positively is `ok`; a force up
  applied in RAM and RTC memory, survives resets without power loss but not
  a power loss), `persist_unconfirmed` (a `clear` or force down whose outcome
  NVS could not confirm and whose fence NVS could not confirm either: NOT
  applied, protected now and after resets without power loss, but a power
  loss before the next reset may let it win; total NVS failure cannot be made
  durable), `identity_unverified` (the NVS epoch exists but cannot be read: a
  `clear` or force down is refused with the state unchanged, a force up applies
  in RAM only; retry once storage reads), `no_mem`. Refusals carry `state` too.

### Updates refused by brownout protection

| report | state | detail |
|---|---|---|
| `ota_status` (MQTT `ota_update`, Jobs) | `dropped` | `power_protect`. Checked at worker entry (before `accepted`), after the ack flush and fleet spread (before IN_PROGRESS and the suspend: a Jobs execution stays QUEUED, retried in 10 min), immediately before the download starts, and before the image is selected (the IN_PROGRESS execution is retried the same way). May therefore follow an `accepted`. |
| `ambit_ota_status` | `failed` | `power_protect`, terminal and per channel not started (checked at entry, after the ack flush / spread, after the quiesce right before the download, and per channel inside the OTA_BEGIN transaction, after its channel wait and wake, immediately before the send; see power-protect.md "Destructive primitives") |
| `ambit_flash_status` | `failed` | `power_protect` (entry, after the ack flush, after the suspend right before the release fetch, and per channel inside the loader, after its flash setup, immediately before the first erase command); channels not started report `skipped` / `power_protect`; a started channel always finishes |
| `ambit_attach_status` (attach-time update) | `waiting_power` | held, re-checked every 10 min |

## OTA admission failure details

The existing non-persisted `ota_status` object and Jobs `statusDetails.reason`
keep their shapes and previous failure strings. Signed-image admission adds:
`signature_invalid`, `running_manifest_invalid`, `candidate_manifest_invalid`,
`present_versions_invalid`, `candidate_cannot_read_present`,
`fallback_cannot_read_written`, and `qualified_fallback_mismatch`.
A diagnostic persistence failure adds `refusal_persist_failed: <policy reason>`
for these new failures only; pre-existing failure detail strings are unchanged.
A failure is reported after the OTA handle is aborted, workload and comms resume,
and bounded refusal persistence is attempted. It never implies a new boot slot
or applied-ID latch. Firmware URL query credentials are not diagnostic fields.
See [Signed images](signed-images.md) for the compatibility rule.


### Restart reason in pong (remote diagnostics, additive)

The pong also carries `reset_reason` (the §9.2 enum) and `boot_count`
immediately after `uptime_ms`. Every earlier key keeps its value and encoding:

```json
{"type":"pong","id":"…","device_id":"…","fw":"2.18.0","uptime_ms":42,
 "reset_reason":"brownout","boot_count":412,"signed":true,"storage":{…}}
```

### Brownout protection state in pong (additive)

The pong also carries `power_protect` (`normal`, `no_flash` or `hold`,
§9.6) right after `boot_count`. Every earlier key keeps its value and encoding:

```json
{"type":"pong","id":"…","device_id":"…","fw":"2.19.0","uptime_ms":42,
 "reset_reason":"brownout","boot_count":412,"power_protect":"no_flash","signed":true,"storage":{…}}
```

### Running-image metadata in pong (A5 additive)

The existing pong `type`, `id`, `device_id`, `fw` and `uptime_ms` fields keep
their values and encodings. A5 appends:

```json
{"signed":true,"storage":{"readable":[1],"written":1,"fallback":1}}
```

These are members of the pong object, not an envelope. `signed` is a boolean
reporting this running build's signed-app startup/update policy. `storage`
contains its signed compiled manifest versions, or null if unavailable.
USB `identity` carries the same two fields. A pre-A5 pong with no `signed`
field counts as unsigned; a silent device or malformed field is not proof.
The explicit legacy fleet rollout flag requires a fresh unsigned reply plus
a published pre-signing asset strictly below the reviewed boundary and its
GitHub asset digest. Normal fleet deployment requires the pinned signed root.
This does not change stored events, publisher envelopes or OTA report fields.
