# `--json`: machine-readable output

`ewr --json` turns stdout into a stream of JSON objects, one per line (JSON
Lines), for callers driving EWR from another language. Nothing else is written
to stdout in this mode: human text goes to stderr, the hardware trace goes to
`ewr_trace.log` as always.

```bash
ewr --status --model L3150 --json --no-update
```

```json
{"v":1,"type":"hello","seq":0,"t":0,"ewr":"1.5.1","platform":"windows","command":"status","model":"L3150","flags":{...}}
{"v":1,"type":"event","seq":1,"t":31,"code":"db.loaded","level":"info","stage":"database","message":"...","index":null,"total":null,"fields":{}}
{"v":1,"type":"result","seq":9,"t":9412,"command":"status","ok":true,"exit":0,"error_code":null,"error":null,"data":{...}}
```

## What you may rely on

These are the promises. Everything else is an implementation detail.

1. **Exactly one `hello` first and one `result` last**, on every run, whatever
   goes wrong - including a printer that never answered and a command line that
   was rejected. If the stream ends without a `result`, EWR was killed.
2. **A consumer that reads only `hello`, `result` and the exit code never needs
   updating.** Events are progress detail; the outcome is the `result` line.
3. **Within a contract version `v`**, no key is removed, renamed or changes
   type, and no `code` or `error_code` is reused for a different meaning.
4. **Documented keys are always present**, with `null` where a value is unknown.
   Treat an absent key the same as `null` anyway - see rule 5.
5. **New things may appear in any release**: new event `code`s, new `fields`
   keys, new `data` keys, new `error_code` values, new line `type`s. A consumer
   must ignore what it does not recognize rather than fail.
6. **`message` is human English.** It is free to change and will eventually be
   translated. Never parse it, never match on it. The same goes for anything on
   stderr.
7. **Numbers are numbers.** EEPROM addresses and values are integers, not
   `"0x2B"` strings. Only `fields` is string-to-string, because it carries
   whatever an event has to say.
8. **If the contract ever has to break**, `v` goes up and the previous version
   stays available through `--json-version <n>` for at least two releases.

## Envelope

Every line carries these:

| Key | Type | Meaning |
| --- | --- | --- |
| `v` | int | Contract version. `1` today. |
| `type` | string | `hello`, `event` or `result`. Ignore any other value. |
| `seq` | int | 0-based, one up per line. A gap means a line was lost. |
| `t` | int | Milliseconds since the run started. |

## `hello`

| Key | Type | Meaning |
| --- | --- | --- |
| `ewr` | string | EWR version, e.g. `"1.5.1"`. |
| `platform` | string | `windows`, `linux` or `macos`. |
| `command` | string | `status`, `dump`, `list`, `dry-run`, `reset`, `find-addresses`, `find-key`, `restore`, `restore-all`, `info`, `nozzle-check`, `head-clean` or `power-clean`. |
| `model` | string/null | What `--model` named, before matching. `null` when not given. |
| `flags` | object | The switches that change behavior: `no_update`, `yes`, `force_yes`, `cartridge`, `usb_soft_reset`, `interface` (int, 0 = automatic), `ip` (string, the `--ip` address, or `auto`; `null` on a USB run). |

## `event`

| Key | Type | Meaning |
| --- | --- | --- |
| `code` | string | Stable identifier, e.g. `exec.write_verified`. Switch on this. |
| `level` | string | `info`, `warning` or `error`. Trace detail stays in `ewr_trace.log`. |
| `stage` | string | `general`, `database`, `update`, `detect`, `handshake`, `read`, `write`, `verify`, `commit`. |
| `message` | string | Human English. Do not parse. |
| `index` | int/null | Step number within a sequence of `total`, when there is one. |
| `total` | int/null | Length of that sequence. |
| `fields` | object | String to string. Keys are as stable as `code`. |

Codes are namespaced by layer (`db.`, `usb.`, `snmp.`, `exec.`, `d4.`,
`end4.`, `update.`, `session.`, `maintenance.`). A release can add codes; it
will not repurpose one.

Events that carry `fields` so far (every value is a string; numbers are decimal):

| Code | Fields |
| --- | --- |
| `usb.soft_reset_wait` | `limit_ms`: how long EWR will wait for the printer to finish re-initializing |
| `usb.soft_reset_settled` | `elapsed_ms`: how long it took |
| `usb.soft_reset_settle_timeout` | `limit_ms`, `elapsed_ms` |
| `usb.print_jobs_waiting` | `queue`: the Windows print queue, `port`: its USB port (`USB001`), `jobs`: how many of its jobs are not yet printed. Warning: the printer did not answer, and jobs are waiting for it |
| `usb.ready_print_driver` | `queue`, `port`. Warning: the printer did not answer, and the queue on its port uses Windows Ready Print's "Microsoft IPP Class Driver" |

Both come from the first USB session of a run that ends with the printer silent, one event per queue; a later silent session in the same run repeats neither.

| Code | Fields |
| --- | --- |
| `session.backup_saved` | `file`: where the backup went (empty when a C API host kept it), `bytes`: how many bytes it holds |
| `session.backup_incomplete` | `answered`, `total`: the preflight left bytes unread, so the backup could not undo all of the write |
| `session.backup_failed` | `bytes`. The backup could not be kept; the run asks the blocker gate whether to go on |
| `session.restore_other_printer` | `file_serial`, `printer_serial`: a restore file names another printer |
| `session.range_reads`, `session.single_reads` | `bytes`, `requests`: whether a long read went by ranges or byte by byte |
| `session.alternate_key_retry` | `unchanged`: how many bytes kept their old value although every write was acknowledged. The writes go once more with the model's alternate keyword |
| `maintenance.sending` | `route`: `factory`, `remote` or `factory_print`, `group`: `all`, `black` or `color` |
| `maintenance.box_free` | `free`: the maintenance box's free space, 1 to 100, before a power cleaning is confirmed. Advice only: EWR does not know how much room a power cleaning needs, and an unknown or absent level sends no event. A box that reports 0, or none fitted, is a blocker instead (`MAINTENANCE BOX FULL`, `NO MAINTENANCE BOX`): it stops the cleaning unless the blocker callback, or `--force-yes`, lets it go on. Behind another objection it is asked on its own, and each one let through is in `overrides` |
| `maintenance.started` | `state`: the printer's state when it was first seen at work |
| `maintenance.expected` | `seconds`: how long the printer says the cleaning takes, from its status report. Not every printer says; EWR watches at least that long plus a margin |
| `maintenance.silent` | `seconds`: when the printer first left a status query unanswered after print data, which it does while it works on the job |
| `maintenance.fallback` | `from`: `factory`, `to`: `remote` or `factory_print`, `reply`: the refusal (`\|\|:84:NA;`). The cleaning is sent as print data instead, once |
| `maintenance.done` | `seconds`: from the send until the printer was idle again |
| `maintenance.error` | `error`, `error_code`: what the printer reported while at it |
| `maintenance.refused` | `reply`: the printer's answer to the maintenance command |
| `maintenance.pad_delta` | `counter`, `before`, `after`, `max`: what a cleaning did to one waste counter |

## `result`

| Key | Type | Meaning |
| --- | --- | --- |
| `command` | string | Same value as in `hello`. |
| `ok` | bool | True only when the command did what it was asked to. |
| `exit` | int | The process exit code: `0` done, `1` stopped or failed, `2` bad command line. |
| `error_code` | string/null | Stable reason when `ok` is false. |
| `error` | string/null | Human detail. Do not parse. |
| `data` | object | Command payload, below. Present (possibly empty) on every result. |

### `error_code` values

| Value | Meaning |
| --- | --- |
| `bad_usage` | The command line was rejected. Exit 2. |
| `another_run` | Another EWR run holds the printer. |
| `device_not_found` | No Epson interface answered, or only another printer than the one this run is for (from 1.6.3; the event `usb.wrong_printer` says so). Nothing was written. |
| `interface_not_found` | `--interface <n>` names an interface that is not present. |
| `database` | `database.json` is missing, empty or unreadable. |
| `model_required` | The command needs a model and none was given or detected. |
| `model_unknown` | `--model` matched nothing usable. |
| `model_ambiguous` | `--model` matched several models. |
| `model_mismatch` | `--model` names something other than the printer that answered. |
| `not_supported` | The model cannot do this (a Replay dump has no read key, no ink map for `--cartridge`, an entry with no reset addresses yet, a JIG-mode model's dump), or cannot over this connection (a printer that locks its EEPROM over the network, a JIG-mode model, whose writes need USB). |
| `read_failed` | The printer did not answer the read. |
| `incomplete_dump` | Some addresses went unread; the file is not a backup. |
| `blocked` | A gate stopped the run: a printer error, a database conflict, or a confirmation that was not given. Nothing was written. |
| `write_failed` | The write session failed. Some writes may have been applied. |
| `write_unverified` | Writes were acknowledged but the read-back did not confirm them. |
| `io_error` | A file could not be written. |
| `bad_backup` | The `--restore` file is not a backup or dump EWR can use, names another model, or holds none of the model's bytes. Nothing was written. |
| `send_failed` | A maintenance command could not be sent, or the printer refused it. |
| `not_started` | The printer took a maintenance command but never set to work. |
| `printer_error` | The printer reported an error while it worked on a maintenance command. |
| `timed_out` | The printer was still at work when EWR stopped watching. |
| `failed` | The run stopped for a reason with no more specific code. Read `error`. A release may replace it with a narrower code, so treat it as "something went wrong", never as a particular thing. |

Every way a run can stop names one of these. `failed` is the last resort, not
the common case: if you meet it where the table promises something narrower,
that is a bug worth reporting - a caller is promised it can act on `result`
alone, and a code it cannot branch on breaks that promise.

### `data` by command

**status** and **dry-run**

```json
{
  "model": "L3150",
  "detected_model": "L3150",
  "printer": {"state": "ERROR", "state_code": 0, "error": "INK OUT", "error_code": 5,
              "truncated": false, "serial": null,
              "maintenance_box": null, "maintenance_box_status": null,
              "inks": [{"color": "Black", "code": 0, "level": 43, "status": "OK"}]},
  "counters": [{"address": 12, "value": 0}],
  "pads": [{"name": "Main Pad Counter", "kind": "main", "used": 0, "max": 46750, "percent": 0}],
  "pads_total": 1,
  "reset_covers": [{"kind": "main", "name": "Main Pad Counter", "readable": true},
                   {"kind": "platen", "name": "Platen Pad Counter", "readable": false}],
  "planned_writes": [{"address": 12, "value": 0}]
}
```

`kind` is how you tell one pad from another without reading English: `"main"`,
`"platen"`, or `null` when the counter does not say which pad it measures. It
comes from the counter alone, never from the group it is filed under: 489
models keep a platen counter inside a group marked `main`, and 87 counters the
database only numbers ("Waste Counter 3") have a pad nobody knows. Those report
`null`, not a guess. Use the kind to label a pad, never `name`.

Two rules keep `null` from hiding anything:

- **`kind` is a label, not a filter.** Every entry in `pads` has its own limit,
  and any of them can fill first - in 68 of the 78 models with an unnamed
  counter, it has a *smaller* limit than the main pad. Judge a printer by the
  highest `percent` across all its pads, not by the one marked `main`.
- **The printer's own error is the verdict.** `printer.error_code` 16 (SERVICE
  REQUEST) or 44 (CARTRIDGE OVERFLOW) are the waste-pad errors a reset clears.
  `pads` says how close each counter is and can be incomplete: an R220 tracks
  a platen pad the database has no counter for. `reset_covers` lists it anyway.

`used` and `max` are there so you can judge the number yourself instead of
trusting a rounded `percent`, which is `null` when the model has no service
limit on record.

`null` always means "not reported", never zero: an ink the printer says nothing
about has `"level": null` with its own `status` text, while an empty cartridge
has `"level": 0`. Same for `maintenance_box`, which carries its condition in
`maintenance_box_status` because a box can report one without a level.

`maintenance_box` is the box's **free space** as the printer reports it, 0 to
100: a new box is near 100, a full one 0 (#79). Its `maintenance_box_status` is
`EMPTY` at 0, a name the box shares with the ink levels: for a box it means no
space is left, the box is full. The values have always been the printer's own
and are unchanged; only this description is new.

`detected_model` is what the printer said it was, when the caller ran detection
- `null` means nobody asked, not that nothing matched. `ewr --status` fills it;
the C API leaves it null and offers `ewr_detect_model` instead.

`planned_writes` is `null` for `status` and the list a reset would write for
`dry-run`. A counter that went unread has `value: null`.

`pads` holds the pads that could be read whole; `pads_total` is how many pad
counters the database defines for the model - the most `pads` can ever hold.
They differ when a counter's bytes did not all come back, so
`pads: [], pads_total: 2` means "could not read them", while `pads_total: 0`
means "no counter to read" - an empty `pads` alone cannot tell you which.

`pads_total` counts counters, not physical pads. A pad the database knows how
to reset but not how to read as a usage number is not in it: an R220 has a main
and a platen pad, both reset, but only the main one has a counter, so it
reports `pads_total: 1`.

**`reset_covers` is every pad a waste-pad reset clears, readable or not.**
`pads` answers "how full", and only for pads with a counter; this answers "what
would a reset clear". The two differ on 809 of the 1337 resettable models.
669 have no counter at all, so their `pads` is always empty while a reset still
writes them - an L6490 reports `pads_total: 0` and
`reset_covers: [{"kind": "platen", "readable": false}]`. The other 140 have a
counter for one pad and none for another the reset also clears, like an R220's
platen pad.

- `kind` is `"main"`, `"platen"`, or `null` for a pad nobody has named. A known
  kind appears at most once.
- `readable` is whether EWR has a counter for that pad - whether it can ever
  appear in `pads` - not whether this particular read worked. The readable
  entries are exactly the pads `pads` reports when the read succeeds.
- A pad with `readable: false` has no fill level to judge, so the printer's own
  error code is the only thing that says it is full.
- It is worked out from which bytes each counter reads and which bytes the
  reset writes, not from how the database groups them: groups can mix pads,
  and an E-300's single group labelled main also holds the platen counter.
- `[]` when the reset clears no pad, which is a `dry-run` with `target: "ink"`.
  `null` for a Replay model, whose dump is opaque bytes: which pads it clears
  is unknown, not none.

`planned_writes` is where every byte a reset would touch shows up, whether or
not it belongs to a pad EWR can read.

**A `dry-run` that could not read the printer fails.** It still reports the
plan, because the plan comes from the database and is worth seeing, but it
returns `error_code: "read_failed"` and exit 1 with `printer: null` - a plan
under `ok: true` would read as "this is what your printer needs", and nothing
was read from any printer.

`status` and `dry-run` fill `data` whether the read worked or not, so a caller
that got nothing still learns which model it asked about, how many pad
counters that model has and which pads a reset would clear: `printer: null`,
`counters: []`, `pads: []`, and `pads_total` and `reset_covers` from the
database.

A Replay model carries no read key, so its `status` has empty `counters` and
`pads` and `reset_covers: null`, and its `dry-run` reports
`planned_writes: null` plus `replay_packets` and `replay_writes`: a captured
dump is opaque bytes, and their count is all that can be said about it before
it is sent.

**dump**

```json
{"model": "R220", "file": "ewr_dump_R220_1789854673.txt", "answered": 256, "total": 256,
 "values": [{"address": 0, "value": 0}]}
```

From 1.6 a dump reads the low page (up to `0xFF`) plus every byte the database
names above it, so it holds everything `--restore` may need; `--dump --full`
reads all of `0..mem_high`. The file's header names the printer (`# serial:`,
`# device_id:`, `# address_length:`); the body is unchanged, so two dumps still
diff line for line.

**list**

```json
{"interfaces": [{"index": 1, "class": "USBPRINT", "interface_number": null, "path": "\\\\?\\usb#...",
                 "device_id": "MFG:EPSON;...", "model_match": "R220"}],
 "network_printers": [{"address": "192.168.1.23", "device_id": "MFG:EPSON;...",
                       "reported_model": "L3150 Series", "model_match": "L3150"}]}
```

`index` is what `--interface <n>` takes. `interface_number` is the USB
interface (`mi_02` is `2`), `null` when the device is not composite.
`network_printers` are the Epson printers that answered a broadcast on this
machine's networks; `address` is what `--ip` takes. `--list` fails with
`device_not_found` only when both lists are empty.

**reset**

```json
{"model": "R220", "target": "waste", "phase": "done",
 "writes": {"verified": 5, "total": 5}, "alternate_key_used": false, "committed": true,
 "verification": {"ran": true, "mismatches": 0, "unread": 0, "unchanged": 0},
 "before": [{"address": 12, "value": 0}], "after": [{"address": 12, "value": 0}],
 "overrides": [{"gate": "blocker", "detected_model": null, "error": "INK OUT", "error_code": 5}]}
```

`target` is `waste` or `ink`. `phase` is `not_started`, `aborted`,
`device_not_found`, `write_failed`, `done` or `not_supported`. `not_supported`
means nothing was written because EWR cannot do this reset: the way the run
reached the printer cannot reach its EEPROM (over the network, the printer
refused every EEPROM read; a JIG-mode model, written only over USB), or the
model has nothing EWR can write (no reset addresses yet). `not_started` with
`read_failed` is a reset that does not run blind - the cartridge ink reset, a
restore - finding the printer silent at its preflight read.

**`done` is not `ok`.** `done` says the writes were acknowledged. A printer can
acknowledge every write and keep its old values, so the read-back that follows
has the last word: when a byte reads back with anything but the value written,
the run ends `ok: false` with `error_code: "write_unverified"`, `phase: "done"`
and the count in `verification.mismatches`. A byte that does not answer the
read-back (`verification.unread`) leaves the verdict to the writes. The one
exception is a byte that a first read-back found unwritten: when the check after
the second try with the alternate keyword (below) does not reach it, it stays a
mismatch.

`verification.unchanged` (from 1.6) counts the mismatches that still hold the
value the preflight read: the printer acknowledged the write and dropped it.
Some printers answer a write key that is not theirs that way, any key at all
drawing `||:42:OK;`. When every mismatch is unchanged and the model has an
alternate keyword, the writes go once more with it and the read-back runs
again; the result describes that second pass. A printer that refuses the
alternate keyword there tells keys apart, so the primary one was its own
(event `session.alternate_key_refused`) and the result stays the first
pass's. Printers that refuse a key
instead, with `||:42:NG;` or `||:42:NA;`, get the alternate keyword on that
write right away. `alternate_key_used` is true when the alternate keyword is
what worked: the database's primary keyword is wrong for that printer.

`overrides` lists every gate that objected and was told to go ahead anyway -
by `--force-yes`, a typed yes, or a host callback - in the order they were
passed, and is `[]` when nothing objected. A run that wrote past an objection
says so here, not only in the events:

- `"gate": "model_mismatch"` - the printer reported `detected_model`, not `model`.
- `"gate": "blocker"` - the printer's own state: `error` is its name (`INK OUT`,
  `PRINTER BUSY`, ...) and `error_code` the printer's error code, `null` when the
  objection was not a printer error.
- `"gate": "db_conflict"` - the database's sources disagree about this model.

- `"gate": "backup"` - the backup of what the write overwrites could not be kept
  (`detail`: `"not_saved"`) or came back short (`"incomplete"`).
- `"gate": "unit_mismatch"` - a restore file names another printer's serial,
  given in `detail`.

Every entry has all five keys - `gate`, `detected_model`, `error`, `error_code`
and `detail` - `null` where one does not apply.

`backup` is what EWR kept before the first write: every byte the write
overwrites, as the preflight read it.

```json
"backup": {"file": "backups/R220_unknown_20261024T183651Z.json", "bytes": 5, "complete": true,
           "values": [{"address": 12, "value": 0}]}
```

`file` is `null` when a C API host kept the backup itself. `backup` is `null`
when the printer did not answer the preflight, so there was nothing to keep.
A backup file is JSON: `{"format": "ewr-backup", "version": 1, "created",
"ewr", "model", "target", "printer": {"transport", "address", "device_id",
"serial"}, "address_length", "bytes": [{"address", "value"}], "complete"}`.

**restore** and **restore-all**

The reset's keys, with `target: "restore"`, and what the file held:

```json
{"model": "R220", "target": "restore", "phase": "done",
 "source": {"file": "backups/R220_unknown_20261024T183651Z.json", "kind": "backup",
            "model": "R220", "created": "2026-10-24T18:36:51Z", "serial": null},
 "planned_writes": [{"address": 12, "value": 0}],
 "skipped": [{"address": 0, "reason": "unmapped"}],
 "missing": [], "unchanged": [62, 63],
 "writes": {"verified": 3, "total": 3}, "verification": {"ran": true, "mismatches": 0, "unread": 0, "unchanged": 0},
 "before": [...], "after": [...], "backup": {...}, "overrides": []}
```

- `source.kind` is `backup` or `dump`.
- `skipped` reasons: `unmapped` (not a byte a reset of this model writes),
  `unread` (the file has no value for it), `above_limit`, `unencodable`, and for
  `restore-all` `identity` (a serial, head-ID, USB-ID or network byte, never
  written).
- `missing` lists the model's counter bytes the file does not hold at all - a
  dump made before 1.6 stopped at `0xFF`.
- `unchanged` lists the bytes that already held the file's value and were not
  written. A restore where every byte matched is `ok: true` with
  `writes.total: 0`.

`restore-all` writes every byte of the dump that differs, not only the mapped
ones, and runs only on the unit the dump came from; it is in builds made with
`EWR_RESTORE_ALL` only, and answers to the typed word `restore-all`, never to
`--json` or `--yes`.

**info**

```json
{"model": "L3150", "printer": {...}, "firmware": null, "serial": "X5NA012345",
 "serial_source": "eeprom",
 "counters": [{"key": "total_print_page_counter", "value": 2214}],
 "first_use": 6012,
 "fatal_errors": [{"kind": "printer", "slot": 1, "code": 0}]}
```

`counters` are the printer's own: pages, passes, cleanings, ink changes. `key`
is stable; a host names it in its own words. `serial_source` is `status` (the
printer's status report) or `eeprom`. `first_use` is the raw value of the date
the printer was first used; its encoding is not known yet. A `fatal_errors`
`code` of 0 means nothing was logged in that slot.

**nozzle-check**, **head-clean** and **power-clean**

```json
{"model": "R220", "action": "head-clean", "level": "normal", "group": "all",
 "phase": "done", "route": "factory", "sent": true, "reply": "||:84:OK;",
 "started": true, "seconds": 41,
 "printer_before": {...}, "printer_after": {...},
 "pads_before": [...], "pads_after": [...], "overrides": [],
 "fallback_from": null, "silent_while_working": false, "expected_seconds": null}
```

- `route` is `factory` (the model's own maintenance command, from its database
  entry), `remote` (ESC/P2 remote mode, sent as print data) or
  `factory_print` (the factory command sent as print data, `ESC |`). The last
  comes from `fallback_from`, or from a flag the CLI does not document.
- `phase` is `not_started`, `aborted`, `not_supported`, `device_not_found`,
  `send_failed`, `never_started`, `error`, `timed_out` or `done`. Only `done`
  is `ok: true`: the printer was seen at work, or stopped answering after
  print data, and then idle again.
- `silent_while_working` (from 1.6) is true when the printer did not answer
  while it worked on print data. Print data and the status query share one
  channel, and the query waits behind the job, so the printer is not watched
  at work there. `started` is true in that case too. For a cleaning,
  `pads_before` against `pads_after` shows whether it ran. A printer that
  sends its status by itself during the job is watched from that instead,
  and this stays false.
- `fallback_from` (from 1.6) is `factory` when the printer refused the
  factory command with `||:84:NA;`, which means nothing ran. Then the
  cleaning was sent as print data instead, once, and `reply` keeps the
  refusal. At level `normal` and for `power-clean` that is the printer's own
  cleaning (`route` is `remote`); at any other level, the same factory
  command inside a print job (`route` is `factory_print`).
- `expected_seconds` (from 1.6) is how long the printer said the cleaning
  takes, or null when it did not say (most printers say nothing while they
  work on print data). A `timed_out` cleaning was still running when EWR
  stopped watching, and the printer finishes it on its own.
- `pads_before` and `pads_after` are the waste counters before and after, as in
  `status`'s `pads`, so a caller can see what a cleaning used.
- `overrides` has the reset's shape: five keys per entry, `detected_model` for a
  `model_mismatch`, `error` and `error_code` for a `blocker`.

**find-addresses**

```json
{"model": "R220", "file": "R220-found-addresses.json", "passes": 3, "short_passes": 0,
 "cleanings": "ewr",
 "trends": [{"addresses": [12, 13], "pair": true, "values": [0, 40, 91],
             "deltas": [40, 51], "direction": "rising"}]}
```

From 1.6 EWR can run the two head cleanings itself (`cleanings: "ewr"`), which
is what lets this command run under `--json` at all: it needs `--yes`, the
consent to the ink the cleanings use. `"panel"` means a person started them.
EWR sends the model's own cleaning command only when the printer matched the
entry; on any other printer - one `--find-key` found a borrowed key for - it
sends the printer's own normal cleaning as print data, since one model's
cleaning byte can be another model's ink charge. `--find-addresses` has no
`--dry-run`. A cleaning that does not complete ends the run with the code a
maintenance command would give it: `send_failed`, `not_started`,
`printer_error`, `timed_out`.

**find-key**

```json
{"printer": "Stylus Photo R220", "completed": true, "tried": 131,
 "answers": {"value": 1, "refused": 130, "empty": 0, "silent": 0, "other": 0},
 "keys": [{"read_key": 15120, "address_length": 1, "value": 0, "models": ["R230", "R220"]}]}
```

`printer` is the name the printer reports, `null` when it reported none. `answers`
counts how the reads were answered, one read per key: `value` (the key works),
`refused` (`:41:NA;`), `empty` (`||:;`, no action code echoed), `silent` (no reply
in three tries, each in a fresh session) and `other`. `keys` lists only the keys that returned a value, with the byte read
at address 0 and the database entries that use the key; it is `[]` when none did.

With `--all-keys`, and only when no database key fits and the printer answered
them with something other than a bare `||:;`, the same payload instead reports
the full 2-byte sweep: `tried` then counts the keys the sweep reached, which is
every candidate on a miss and only the keys up to the hit on a match, since the
sweep stops there. **`models` is `[]` for a key no entry carries** - the sweep's
whole purpose is finding one - so a caller must not assume `models[0]` exists.
`completed` is still the difference between a sweep that ran its course,
whether or not it found anything, and one cut short by an error.

The sweep runs one pass per address width, 2-byte then 1-byte, and reports both
as a single search: `tried` and `answers` cover every key either pass reached,
so a complete miss counts close to twice 65,536. Each entry in `keys` carries
its own `address_length`, which is how a caller tells which width answered - the
key itself is 2 bytes at both widths. The payload is emitted after each pass, so
a run stopped partway still reports what the finished passes found.

A search that ran to the end is `ok: true` whether or not it found a key - read
`keys`. `completed` is `false`, with `read_failed` or `device_not_found`, when it
stopped early; `tried` and `answers` then cover the keys it got to.

## Answering gates without a keyboard

`--json` never prompts: there is no one to ask. A run that would need an answer
stops with `error_code: "blocked"` and writes nothing. Give the answers on the
command line instead - `--yes` for the reset, restore or maintenance
confirmation, `--force-yes` to
overrule a printer error or a database conflict as well. Without `--model`,
`--json` uses the model the printer reports, as `--yes` does, and stops with
`model_required` when it reports none the database knows. `--force-yes` is the
one that can write to a printer in a state EWR would rather not touch; see the
README before reaching for it.
