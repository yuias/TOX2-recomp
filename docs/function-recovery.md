# Function recovery

Function recovery uses Ghidra for function starts and data references, and this
repository's own decoder for function extents. Ghidra's stock PowerPC language truncates some
functions at the Cell-only vector load/store instructions (`lvlx`, `lvrx`, `stvlx`, `stvrx` and
their `l` variants) that it cannot decode, so `recover` re-derives every function body itself
from the seeds. The Cell PPU language of `ghidra-export --cell` (see
[Ghidra cross-check](analysis-tools.md#ghidra-cross-check)) removes this truncation in Ghidra
itself, and the committed summary is made with it. `recover` also resolves `bctr` jump tables,
recognises import thunks, resolves lv2 syscall numbers over the recovered control-flow graph and
reports coverage. The SPU programs that are embedded in the executable and in libsre have their own recovery,
`spu-recover`; see [On the SPU images](#on-the-spu-images).

## Commands

```sh
python tools/ps3tool.py ghidra-export  <elf> --cell --timeout 43200
python tools/ps3tool.py ghidra-summary <elf> --ghidra generated/ghidra/eboot_ghidra_cell.json -o config/BLJS10188/ghidra_summary.json
python tools/ps3tool.py recover        <elf> -o config/BLJS10188/functions.json
```

- `ghidra-summary` reduces the large `ghidra-export` JSON to a small file: function starts,
  names (only non-default ones), bodies, references from data into `.text`, Ghidra's code and
  data ranges, and the `bctr` sites. It records the SHA-256 of the ELF, the `.text` range and
  the Ghidra version and language, and prints a count for each kind of entry. The summary
  contains addresses and names only, never instruction words.
- `recover` needs no Ghidra installation. It reads the committed summary
  (`--ghidra-summary`, default `config/<title ID>/ghidra_summary.json`) and combines it with its own
  seeds: `bl` targets, function-descriptor (OPD) entries, the entry point, exports and
  extra seeds. It then partitions the code range into functions until the set of functions
  no longer changes. The code range is `.text` plus the executable sections that adjoin it
  (the small initializer and finalizer sections), up to but excluding the import stubs.
  `disasm`, `ghidra-diff` and `probe` still work on `.text` alone. It writes the function
  database (`-o`, default `generated/analysis/functions.json`), a report (`--report`, default
  `generated/analysis/recovery_report.json`) and the list of recovered starts that Ghidra
  lacks (`--seeds-out`, default `generated/analysis/ghidra_seeds.txt`).
  An executable can use several TOCs. `recover` finds them from the function descriptors
  (the entry TOC first), accepts OPD seeds of any of them, and tries each TOC when it
  resolves a jump table. When the TOCs that yield a table disagree, the table from the TOC of
  the owning function's descriptor (the nearest descriptor start at or below the site) is
  used; if that does not single one out, the site is listed as `ambiguous_toc`.
  The entry count of a switch comes from its bound compare (`cmplwi crN,rZ,K`). When no
  `bgt` or `bge` leaves the table path, a `ble crN` that is the only way into the table block
  is used instead. The index register is followed from that `ble` back to the compare through
  the copies made in between (`mr`, `extsw`, `clrlwi`, `clrldi`), and the compare counts only
  if the compared register holds the same value, found by following both registers back
  through copies. If the compare block follows a `blr` or `b` and a single jump is the only
  way into it, the search continues once from that jump, which covers a copy made in the
  prologue.
- `--no-ghidra` runs `recover` without a summary, from the ELF's own seeds only. Without
  it, a missing default summary is an error that points at `ghidra-summary` and
  `--no-ghidra`.
- `--prologue-seeds` additionally seeds code that looks like a function prologue after a
  flow boundary. It is off by default; the report counts such candidates either way.
- `--max-rounds N` limits the partition rounds (default 64).
- `--nids` and `--syscalls` select the name tables (default: the committed ones).

`recover` exits with 4 if the summary does not match the ELF's hash or `.text` range, and
with 8 if the partition does not converge within `--max-rounds`. In the second case the
function database is not written.

## Extra seeds

`config/<title ID>/extra_seeds.json` lists function starts that neither Ghidra nor the `bl` scan
provides:

```json
{"schema": 1, "seeds": [{"addr": "0x00012340", "reason": "..."}]}
```

`reason` is a free-text justification. `recover` reads the file by default when it exists
(`--extra-seeds PATH` selects another one, which must exist). The entries are counted as
`manual` seeds. The committed file has no seeds so far (`"seeds": []`). Two kinds of reason
are meant for it:

- a hand-written explanation, for a start that Ghidra missed and that would otherwise be
  absorbed into the body of a neighbouring function;
- `ghidra-feedback`, for starts that Ghidra reported only after being given the recovered
  starts (see below).

## Feeding recovered starts back to Ghidra

`recover` writes the starts it found that Ghidra's summary lacks to `--seeds-out`. Passing
that file to `ghidra-export --seeds-file` seeds a second Ghidra run with them. The file
holds one hex address per line; blank lines and `#` comments are ignored. The seeded run
needs its own project directory and output file so that the base export is left alone:

```sh
python tools/ps3tool.py ghidra-export  <elf> --cell --timeout 43200 --seeds-file generated/analysis/ghidra_seeds.txt --project-dir generated/ghidra/project_seeded -o generated/ghidra/eboot_ghidra_seeded.json
python tools/ps3tool.py ghidra-summary <elf> --ghidra generated/ghidra/eboot_ghidra_seeded.json -o generated/ghidra/summary_seeded.json
python tools/ps3tool.py recover        <elf> --ghidra-summary generated/ghidra/summary_seeded.json -o generated/analysis/functions_seeded.json --report generated/analysis/recovery_report_seeded.json
```

Function entries in the seeded summary that are missing from `config/<title ID>/functions.json` are
candidates for `config/<title ID>/extra_seeds.json` with the reason `ghidra-feedback`. The committed
`config/<title ID>/ghidra_summary.json` always comes from the base export (entry point and exports as
the only seeds), so it does not depend on an earlier recovery run.

## On this executable

`recover` on the BLJS10188 executable with the committed summary (re-run with
the current tools; `config/<title ID>/functions.json` comes out byte-identical, in about 27 s):

- 29,196 functions. The seeds, by source (a function can have several): Ghidra 28,962 in `.text`,
  function descriptors 26,911, `bl` targets 12,757, data references 12,136, data pointers 36,
  and the entry point.
- 173 import thunks, no slot mismatches, none that no `bl` reaches.
- Two TOCs in the descriptors: `0x010b6330` (the entry TOC) and `0x010c62d0`. `.opd` holds
  descriptors of both, interleaved. Jump tables: 512 `bctr` sites, 512 resolved (10,044 targets,
  3,907 distinct), none unresolved.
- Code range `0x00010200..0x00c8f408`; 3,025,208 of 3,275,906 `.text` words are owned (92.3%).
  The 250,698 uncovered words are mostly code that no seed reaches (239,407 words in 4,727
  runs); 9,384 are jump tables.
- 267 `sc` sites, 266 with a resolved syscall number, 1 unresolved.
- `functions.json` is 3.8 MB and `ghidra_summary.json` is 6.7 MB.

With `--no-ghidra` the same executable gives the same 29,196 functions, all 512 jump tables and
266 of 267 syscall numbers: the descriptors and `bl` targets already find every start. The
difference is in the classification of uncovered words (1,386 words of data instead of 1,400, and
239,421 words of code instead of 239,407), because Ghidra's data ranges are missing. The
function database differs in `input.ghidra_summary_sha256` and in the sources it records.

The North American executable, BLUS31397, was recovered without Ghidra, which the comparison above shows to be
enough: 29,300 functions, 175 import thunks, all 510 jump tables and all 267 syscall numbers, with the TOCs
`0x010d6a90` and `0x010e6888`. It has no `ghidra_summary.json`, so its database comes from:

```sh
python tools/ps3tool.py recover <elf> --no-ghidra -o config/BLUS31397/functions.json
```

## On libsre

`libsre.prx` is the firmware SPURS module. The build with `-Pup` relocates it to `0x011f0000` and
writes `generated/inputs/libsre.reloc.elf`; `recover` reads only that relocated file and refuses an
unrelocated PRX. The committed database comes from:

```sh
python tools/ps3tool.py recover generated/inputs/libsre.reloc.elf --no-ghidra -o config/libsre_functions.json --report generated/analysis/libsre_recovery_report.json --seeds-out generated/analysis/libsre_ghidra_seeds.txt
```

- `--no-ghidra`: there is no Ghidra summary for libsre, and the module's own seeds are enough.
  The committed `config/<title ID>/ghidra_summary.json` belongs to the game executable, so passing it would
  fail the hash check.
- No extra seeds: the default `config/<title ID>/extra_seeds.json` is the executable's and is not read for a
  PRX. `--extra-seeds` still selects a file.
- The descriptor scan steps by 4 bytes for a PRX (8 for an executable), because libsre's
  function descriptors sit at 4 mod 8.

Result of the run (the output is byte-identical on a second run, in under a second):

- 352 functions. Seeds by source (a function can have several): function descriptors 352,
  exports 241, `bl` targets 140. There is no Ghidra source and no entry point (a PRX has none).
  Seven functions are reached by a descriptor only, with no `bl` and no export of their own:
  `0x011fb504`, `0x011fea78`, `0x011feb58`, `0x01200060`, `0x012037f8`, `0x01204df8` and
  `0x0120d490`.
- 32 import thunks, no slot mismatches, none that no `bl` reaches. They follow the code and load
  their slots from `0x0121e000`, 4 bytes apart, in import order.
- One TOC for every descriptor, `0x01229ab0` (the module TOC).
- Jump tables: 2 `bctr` sites, both resolved (14 targets), none unresolved.
- Code range `0x011f0000..0x0120d718`, text range `0x011f0000..0x0120db18` (code plus thunks);
  30,136 of 30,150 text words are owned. The 14 uncovered words are the two jump tables.
- 177 `sc` sites, all inside functions and all with a resolved syscall number.
- `libsre_functions.json` is about 43 KB.

## On the SPU images

`spu-recover` recovers the functions of the registry images that have an LS base (14 of the 16, see
[SPU images](analysis-tools.md#spu-images)) and writes one function database per image:

```sh
python tools/ps3tool.py spu-recover
```

It needs neither Ghidra (which has no SPU language) nor a summary: SPU code has no function descriptors and no
TOC, so every seed comes from the image itself. The inputs are `generated/inputs/EBOOT.elf`,
`generated/inputs/libsre.reloc.elf` (`--eboot`, `--libsre`, both checked against the pins), and the registry.
The databases go to `--out` (default: `config/<title ID>/spu` for the images of the executable and
`config/spu` for those of libsre) and the report to `--report` (default
`generated/analysis/spu_recovery_report.json`). `--images a,b,...` limits the run. Exit code 1 means that an
image did not converge within 64 rounds; its database is not written (the images before it are).

- Seeds, recorded as the `sources` of a function: `entry` (the image entry), `extra` (the `extra_entries` of the
  registry), `brsl` (targets of `brsl` and `brasl` inside the image), `constant` (a constant code pointer that an
  indirect branch uses, or that position-independent code builds with a `pic_delta_regs` register),
  `ctors` (function pointers in the GCC `.ctors` list at the start of the first data segment of an ELF image;
  crt0 calls them through a register with `bisl $0,$3`, so no branch names them) and `promoted` (code reached
  from several functions, which becomes a function of its own). The `.dtors` list is read the same way
  (source `dtors`); no function of the committed databases has it. `data` marks a function start that a word
  of a non-code segment of an ELF image points at: descriptor tables whose method slots the code reaches
  through a register (`eboot_bnuscore` copies records of a 4-char id, sizes and five function pointers into a
  registry and calls them with `bisl`), so no constant names the targets. A word counts when it is
  word-aligned, inside a code segment, decodes as an instruction and sits right after a function end or
  padding: skipping `nop` and `lnop`, the word before it is zero (never code), the segment start, or an
  instruction that does not fall through (`bi $0`, `br`, `stop 0x102`, ...). Sizes and flags in the same
  records (`0x94`, `0xb8`, `0x200`) are as small as code addresses but land inside functions, where the
  previous instruction falls through, so they are not taken. A pointer that an init list already names keeps
  the `ctors` or `dtors` source. Of the ELF images only `eboot_bnuscore` gains functions this way; the pointers in
  the other images are all `.ctors` entries. Jump-table
  targets are intra-function edges, as on the PPU side.
- The flow of an instruction is local, because the SPU has no delay slots. `br` and `bra` are local branches
  or tail branches; `brz`, `brnz`, `brhz` and `brhnz` are conditional; `brsl` and `brasl` are calls that
  continue at the next word, except `brsl $r,$+4`, which only reads the program counter; `bi $0` is a return
  and `bi` with another register an indirect jump; `biz`, `binz`, `bihz` and `bihnz` are conditional
  returns (`$0`) or conditional indirect jumps; `bisl` and `bisled` are indirect calls; `iret` is an
  indirect jump to SRR0. `stop 0x101`, `stop 0x102`, `stopd` and a conditional halt with a constant-true
  condition end the flow; every other `stop` code continues. All-zero words are padding, not code.
- The partition works as in `partition.py` for the PPU: a function owns the blocks that its local edges
  reach, code reached from two functions is promoted, and the rounds repeat until the set of functions no
  longer changes (at most 64).
- Constant targets: within a block the tool tracks registers loaded by `il`, `ila`, `ilhu` with `iohl`, `ai`
  from a constant, and `lqr`/`lqa` from a quadword in the image whose preferred word is an address in the
  image's code. A target outside the image's code is `external`; image tracking at run time resolves it, and
  the image that holds it needs an `extra_entries` entry.
- Jump tables (`tools/ps3recomp/spu_jumptab.py`) are matched structurally by walking back from the `bi`: an
  index scaled by `shli`, the table quadword loaded by `lqx`, the word rotated into place by `rotqby`, and
  a `clgti` whose result a `brnz` (or a conditional return, `binz $r,$0`) tests as the bound. The Duff-device
  idiom (`brsl $r,$+4`, an offset from `andi` and `rotmi` added to the program counter, then `bi`) is a
  `computed` table: every value that the mask allows is a target. The table words are data, not code.
- Registry `data_ranges` and the jump-table words are excluded from the code words that count as unowned.

The database `<name>.json` (no instruction words, addresses only) has:

- `input`: SHA-256 of the container, of the image and of the registry entry. `spu-emit` refuses a database
  whose hashes do not match (exit 3);
- `segments`, `entry`;
- `functions`: for each its `entry`, the `sources`, the address `ranges`, the `call_sites` (`site`, `kind`,
  `target`, `link` register), the `returns` and the `indirect` branches (`site`, `kind`, `resolution`
  `constant`, `jump_table` or `unresolved`, the `targets`, the `link` register of a `bisl`, and a `reason` for
  an unresolved one);
- `dispatch_seeds`: the dispatchable set, the addresses an indirect branch can reach (function entries, return
  sites of calls, jump-table and constant targets, `extra_entries`), each with its sources (`return` and
  `jump_table` as well as the function sources);
- `jump_tables`: `site`, `kind` (`table` or `computed`), `table` address (null when computed), `count` and
  `targets`;
- `constant_targets`: `site`, `target`, `image` (`self` or `external`) and `use` (`branch`, or `pointer` for an
  address that is only materialised);
- `unresolved_indirect`: the sites with a reason, for example `$3 is not a recoverable constant`.

The stack-free lowering needs only the dispatchable set, but the call and return view is kept for the report
and for later lowerings. The report has, per image: `functions`, `rounds`, `converged`, `code_words` (`owned`,
`unowned`, `zero`, and `data` for the words of data ranges and jump tables), `unowned_ranges`, `promoted`,
`jump_tables`, `unresolved_indirect`, `external_targets`, `invalid_flow` (`[function, from, to]`: flow that
runs into a word that is not code, for example the return site of a call that never returns),
`rejected_calls`, `rejected_seeds` and `dispatchable`. Stdout has one line
per image and a last line with the number of databases written.

On the pinned inputs (the output is byte-identical on a second run, `16 databases, 0 written`, in about 1 s):

| Image | Functions | Rounds | Owned words | Unowned | Unresolved | External | Promoted | Jump tables | Dispatchable |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| `eboot_spline` | 16 | 5 | 1,106 | 13 | 3 | 0 | 0 | 0 | 41 |
| `eboot_edgelzma` | 38 | 6 | 3,823 | 684 | 8 | 0 | 3 | 0 | 87 |
| `eboot_bnuscore` | 133 | 6 | 18,248 | 2,844 | 14 | 0 | 2 | 1 | 518 |
| `eboot_animation` | 55 | 7 | 4,741 | 128 | 4 | 0 | 0 | 3 | 133 |
| `eboot_updatematrix` | 182 | 14 | 14,567 | 280 | 4 | 0 | 0 | 1 | 608 |
| `eboot_renderparticle` | 73 | 7 | 8,303 | 660 | 4 | 0 | 2 | 0 | 268 |
| `eboot_morph` | 62 | 5 | 3,745 | 114 | 6 | 0 | 0 | 0 | 145 |
| `eboot_skin` | 43 | 5 | 3,811 | 36 | 6 | 0 | 0 | 0 | 100 |
| `libsre_kernel1` | 4 | 2 | 366 | 12 | 0 | 1 | 0 | 0 | 7 |
| `libsre_kernel2` | 3 | 3 | 377 | 14 | 0 | 1 | 0 | 0 | 6 |
| `libsre_system_service` | 18 | 5 | 2,104 | 46 | 2 | 0 | 2 | 0 | 50 |
| `libsre_taskset_pm` | 19 | 4 | 1,766 | 49 | 2 | 1 | 0 | 4 | 89 |
| `libsre_taskset2_exit` | 5 | 3 | 401 | 9 | 0 | 0 | 0 | 0 | 9 |
| `libsre_exit_code_plugin` | 6 | 4 | 441 | 9 | 0 | 0 | 0 | 0 | 11 |
| `libsre_jobchain_pm1` | 32 | 5 | 3,872 | 54 | 3 | 0 | 0 | 1 | 114 |
| `libsre_jobchain_pm2` | 30 | 5 | 3,861 | 57 | 3 | 0 | 0 | 1 | 110 |
| Total | 719 | | 71,532 | 5,009 | 59 | 3 | 9 | 11 | 2,296 |

- Unowned words are non-zero words of code segments that no function owns and that are not data. 2,844 of
  them are in `eboot_bnuscore` (the sound engine core, 21,252 code words), where the seeds reach 18,248
  words. A run that reaches such code stops with `unknown target ls ...`.
- The unresolved sites are indirect calls and jumps through a value that is stored into LS at run time (for
  example the system call entry pointer that tasks read from LS) or passed as an argument. The emitter turns every indirect branch into a computed dispatch, so an unresolved site needs no
  special handling; image tracking finds the target at run time.
- The external targets are one in each of `libsre_kernel1`, `libsre_kernel2` and `libsre_taskset_pm`.
- `libsre_kernel1` needs `data_ranges` for its context (`0x100..0x290`); `eboot_edgelzma` needs
  `pic_delta_regs` (`$126`) and five `extra_entries`.
- The 16 databases are about 380 KB in total.

## Committed files and regeneration

| File | Produced by | Notes |
| --- | --- | --- |
| `config/<title ID>/ghidra_summary.json` | `ghidra-summary` on the base `ghidra-export --cell` | Needs Ghidra with the Cell PPU language installed, and the ELF; regenerate when the Ghidra version, language or base seeding changes |
| `config/<title ID>/extra_seeds.json` | by hand, or from the feedback run | Small and reviewable; edit it directly |
| `config/<title ID>/functions.json` | `recover -o config/<title ID>/functions.json` | Input for later stages; needs only the ELF and the files above |
| `config/libsre_functions.json` | `recover` on `generated/inputs/libsre.reloc.elf` with `--no-ghidra` | The firmware module's database; needs only the relocated file (see "On libsre") |
| `config/spu_images.json`, `config/<title ID>/spu_images.json` | by hand | The SPU image registry (see [SPU images](analysis-tools.md#spu-images)); edit it directly, and run `spu-recover` again |
| `config/spu/<name>.json`, `config/<title ID>/spu/<name>.json` | `spu-recover` | One database per SPU image with an LS base; needs the executable and the relocated libsre (see "On the SPU images") |

None of them contains instruction words or other code bytes. `generated/` is not committed:
the exports, the seeded export and the report stay local.

Run `recover -o config/<title ID>/functions.json` again whenever the recovery code, the summary, the
extra seeds or the name tables change. Two runs on the same inputs write byte-identical
files, so `git diff config/` shows exactly what the change affected. To rebuild all three
from scratch:

```sh
python tools/ps3tool.py ghidra-export  <elf> --cell --timeout 43200
python tools/ps3tool.py ghidra-summary <elf> --ghidra generated/ghidra/eboot_ghidra_cell.json -o config/BLJS10188/ghidra_summary.json
python tools/ps3tool.py recover        <elf> -o config/BLJS10188/functions.json
```

Run `spu-recover` again, once per release, whenever the SPU recovery code or a registry changes; it rewrites only
the databases whose content changed.

## Function database

`config/<title ID>/functions.json` contains:

- `input`: the ELF SHA-256, the summary SHA-256 (`null` with `--no-ghidra`) and the number
  of extra seeds;
- `text`, `code` and `toc`: the `.text` range, the code range that was recovered and emitted,
  and the entry TOC base;
- `functions`: for each function its entry, a name (Ghidra's non-default name, otherwise
  `null`), the sources that found it (`bl`, `ghidra`, `ghidra_data_ref`, `opd`, `entry`,
  `manual`, and `prologue` with `--prologue-seeds`) and its address ranges;
- `import_thunks`: the import stubs, with module, FNID, resolved name and the slot they
  load from;
- `jump_tables`: resolved `bctr` tables with their branch site, table address, entry kind
  and targets;
- `unresolved_indirect`: indirect branches that were not resolved, each with a reason.

## Report

The report is JSON; the same information is summarised on stdout, one line per topic. Its
top-level sections:

| Section | Contents |
| --- | --- |
| `seeds` | Seed counts per source and the rejected candidates with reasons |
| `thunks` | Import thunk count, slot mismatches, thunks that no `bl` reaches |
| `jump_tables` | The TOC set, `bctr` sites, resolved tables and targets, unresolved sites by reason |
| `partition` | Rounds, convergence, functions by source, promoted shared code, tail-edge kinds, invalid flow, rejected calls, external targets, functions seeded only by an unowned `bl` |
| `coverage` | Words owned and not owned in the code range; uncovered runs classified as `zero`, `padding`, `jump_table`, `data` or `code`; prologue candidates by position |
| `ghidra` | Function extents compared with Ghidra's (`equal`, `ours_larger`, `ours_smaller`, `different`, `missing`), Ghidra functions cut at Cell-only vector instructions and whether ours extend past them, Ghidra code not owned by any function, data references by target class, Ghidra starts reached only by branches |
| `syscalls` | `sc` sites and the lv2 number resolved at each by walking the CFG back to the `r11` load, unresolved sites with reasons, and disagreements with `probe` |

Lists in the report are capped unless the field is documented as complete. `coverage`,
`ghidra` and `syscalls` are only present when the partition converged, and `ghidra` is
absent with `--no-ghidra`.
