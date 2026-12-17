# StockingBake

Offline BaseColor and Normal bake executor for Community Shaders Stocking Material bake jobs.
`StockingBakeGUI.exe` is the folder/equipment browser front end; `StockingBake.exe`
is the command-line bake executor used by the GUI and by scripts.

It reads `Data\StockingMaterials\BakeJobs\bake_*.json` (written by the `Bake Texture`
button in Active Equipment) and writes, for every job:

- `dds\<virtual texture path>` — baked BaseColor DDS and, for every Normal source, baked Normal DDS;
  source format/dimensions/mip count preserved.
- `preview\<file>.png` — sRGB preview of a baked BaseColor top mip, or a raw tangent-space preview
  of a baked Normal top mip.
- `manifest.json` — job/parameter provenance and per-texture bake details.

Bake mode never overwrites source textures; all baked files go under the requested
output directory. The explicit live replacement mode writes the current winning
source texture in place (usually the mod's source file) after making a reference
backup; it never invents a new layer.

## Current version

- Tool version: 1.8.1
- Reads StockingMaterial bake job schema `1`.
- The BaseColor math mirrors `ApplyBaseColor`, `SampleWeaveAo`, `ApplyOpacity` from
  `features/Stocking Material/Shaders/Stocking/Stocking.hlsli`:
    - linear RGB; sRGB DDS formats decoded/re-encoded through DirectXTex;
- coverage (`tintOverride`), alpha-driven tint, saturation, hue, brightness using the
  single Multiply colour model; Clip/Thickness colour models were removed;
    - custom weave AO (same normal normalization and curvature mask as
      `StockingMaterial::LoadCustomKnit`) multiplied into RGB; AO does not modify alpha;
    - alpha = `ApplyOpacity(originalAlpha, Transparency, OverallOpacity)`;
    - BC1 output stays BC1 and discards computed alpha;
    - no runtime lighting/specular/anisotropy/glossiness/thickness is baked.
- The Normal math mirrors the Stocking shader's normal path:
    - the source Normal is normalized and lerped toward geometric `N` by `normalStrength`;
    - the custom weave Normal is added in the geometric frame: shader X goes to the bitangent,
      shader Y goes to the tangent;
    - the final `normalize(N + tilt)` is baked back into RGB; the source alpha is preserved;
    - the source format, dimensions and mip count are preserved; BC5 source Z is reconstructed;
    - Normal bake includes `normalStrength`, `knitStrength`, `knitScale`, `knitRotation` and
      the custom weave Normal, so the result is the final fused Normal. Do not re-apply the
      same runtime Normal sliders on top of it.

Normal source paths come from the game's `equipment.normalTextures` array. Old jobs that do
not have that array (or have an empty array) use a filename fallback in the same directory:
`*_d` -> `*_n`, then `*_n`, `*_msn`, `*_normal`. The game exports the authoritative paths
for newly scanned equipment and enriches an old equipment definition from the current actor
when a bake job is written.

### Baked Shader integration (1.8.0)

The game's global **Baked Shader** mode consumes the preset snapshot stored in each
equipment's `BakeJobs\bake_*.json` file. The in-game runtime sliders (glossiness, specular,
anisotropy, fine weight, fibre rotation, highlight and thickness) come from that snapshot;
the old base-colour tint, AO, opacity, normal-strength and weave operations are skipped.
The mode is a manual **Baked Shader** checkbox in the feature's Global Switch page; enabling
it hides every other setting on the page (turn it off to edit again). Equipment whose job is
missing stays on the preview shader.

`manifest.json` therefore stores two hashes:

- `jobHash` — SHA-256 of the complete job file, kept for provenance;
- `bakeSignature` — SHA-256 of a canonical object containing only baked inputs
  (texture path lists, `tintHue`, `tintSaturation`, `tintColorValue`, `tintOverride`,
  `alphaDrivenTint`, `transparency`, `overallOpacity`, `aoStrength`, `normalStrength`,
  `knitStrength`, `knitScale`, `knitRotation`, `knitTargetStd`, `knitFlipY` and
  `knitCustomPath`).

Freshness is decided by `bakeSignature`. Changing only runtime-only sliders and re-exporting
Bake Texture updates the snapshot used by Baked Shader but does not make the baked maps stale.
Changing a baked input does. Source DDS / custom normal file contents are not part of the
signature; only their job paths are.

### Deleted-equipment cleanup (1.8.1)

The game's Active Equipment delete button removes the equipment's `target_*.json`; it does
not touch `BakeJobs` or `BakeOut`. The tool now owns that cleanup:

- On startup and Refresh it resolves each job's `equipment.sourceFile` against MO2/Data.
- A job whose target JSON no longer exists is orphaned. With no active swap marker, the
  tool deletes its `BakeJobs\bake_*.json` and its `BakeOut\<job>` folder.
- If that job still has `swap_markers.txt` entries, or the marker file cannot be read,
  nothing is deleted. The job stays in the list marked as an orphan and baking it is
  refused until the replacement is restored and the tool is refreshed.
  Its `游戏文件与替换` window still permits Restore, but blocks further Replace actions.
- `BakeOut\<job>` folders without a corresponding job are cleaned under the same marker
  rule.
- Clicking Bake Selected / Bake All performs the same resync first, so stale jobs cannot
  be baked after the game deleted their equipment.

CLI equivalent:

```text
StockingBake --jobs <BakeJobs> --out <BakeOut> --mo2-root <MO2 root> --cleanup-orphans <report.json>
```

The report lists removed jobs, removed output folders, blocked orphans and errors.

### Safety guards (1.7.0+)

- **Current baked inputs check**: `manifest.json` records `bakeSignature` over the baked
  inputs listed above. If the game re-exports changed baked values, the old DDS/manifest is
  stale; `--swap` is blocked and the path window marks the rows as expired until the current
  job is baked again. Manifests written before 1.8.0 have no `bakeSignature` and are treated
  as stale.
- **Equipment-level bake lock**: a job with any surviving `swap_markers.txt` entries is
  considered replaced/unrestored. Baking that job is skipped, including inside a
  multi-job run; other unreplaced jobs still bake. Restore the equipment first.
  CLI exit code `3` means at least one job was skipped by this lock.
- **Source preflight**: before a job writes any output, every BaseColor and Normal source
  must resolve as a loose file. Missing paths (including paths that exist only inside
  BSA/BA2 archives), invalid places, and a requested custom weave Normal that cannot be
  read abort the whole job without overwriting its old output. A job with no Normal
  source list is allowed with a warning and bakes BaseColor only.
- **Shared source check**: before replacing any group, all marker files under the output
  root are scanned. If a target source file is currently owned by another replaced job,
  the whole group is blocked (one source may be shared by more than one equipment job,
  especially body BaseColor/Normal maps). The path report carries `sharedMarkerJob`
  and `sharedMarkerTexture`.
- **Skin-map exclusion**: body and hand skin textures (for example the `bodychange`
  actor maps and `femalebody` / `femalehands` DDS files) are never included in target
  lists, bake output, or live replacement. They belong to the actor, not the stocking
  equipment.
- **Group preflight in the GUI**: a group replacement only proceeds when every
  BaseColor/Normal row is resolved, baked, current, unshared, and has no marker conflict.
- **Swap preflight**: a job is checked for a matching baked signature, missing baked DDS files,
  missing source files, and shared ownership before any source file is modified. A
  failed check blocks the whole job.

Known deliberate differences from the in-game preview:

- AO is baked into BaseColor RGB and leaves alpha alone (the previous 21 bake design).
  The in-game shader currently applies AO after lighting and also alters alpha.
- Lower mip levels are regenerated from the baked top mip instead of proving each
  original mip independently. Mip count/dimensions are preserved.
- The custom weave is sampled at its top mip for the AO mask; the shader uses
  `SampleGrad` mip selection.
- The same top-mip weave sample is used for the baked Normal; the lower Normal mips are
  regenerated and renormalized.

## Usage

### Window (recommended)

Run `StockingBakeGUI.exe` (or the packaged `run_gui.bat`). Pick the bake-job directory
(for example `Data\StockingMaterials\BakeJobs`) with “选择文件夹...”. The window
lists each exported equipment task as a group and its BaseColor textures (plus
`[Normal]` entries when the job has them) as children. The summary line shows the
equipment/BaseColor/Normal counts.

- “烘焙选中” bakes the currently selected equipment task.
- “烘焙全部” bakes every equipment task found in the selected folder (recursive scan).
- “打开输出目录” opens the selected output root.
- “游戏文件与替换” opens a second, grouped window that resolves each BaseColor and Normal
  texture’s `Data` reference to its winning MO2 source file (overwrite / mod / game Data),
  shows the provider layer and the baked DDS path, and can copy or open either file.
- “刷新” rescans after you export more equipment from the game.

The window persists its last export/output/MO2 paths in
`%LOCALAPPDATA%\StockingBake\StockingBakeGUI.ini`. A legacy `StockingBakeGUI.ini`
next to the executable is migrated once when the user config does not exist yet. The
current grouping unit is one Stocking Material Bake Job (one Active Equipment row) per
equipment group; its `equipment.textures` and `equipment.normalTextures` are shown below it.

### MO2 tool-mod layout

The distributable MO2 build stores the tools at:

```text
StockingMaterials\Tools\StockingBake\StockingBakeGUI.exe
StockingMaterials\Tools\StockingBake\StockingBake.exe
```

inside the MO2 mod root (mod roots map directly to `Data`; do not add another `Data`
directory). The GUI looks for `ModOrganizer.exe` or `ModOrganizer.ini` while walking up
from the executable to auto-detect the MO2 root, and accepts `--mo2-root <dir>` to override it. The menu
also uses the current MO2 active profile. Store the executable path as the physical
mod path in MO2's Tools/Executables dialog, as is usual for BodySlide.

### Command line

Typical invocation (MO2 root detection of the active profile and `gamePath`):

```powershell
StockingBake.exe --jobs "<MO2 root>\overwrite\StockingMaterials\BakeJobs" `
    --out "<MO2 root>\overwrite\StockingMaterials\BakeOut" `
    --mo2-root "<MO2 root>"
```

Alternatives:

```powershell
# explicit profile / Data directory
StockingBake.exe --job <bake_x.json> --out <dir> --mo2-root <MO2 root> --profile "<profile name>"

# direct merged Data directory (for example when launched through MO2's VFS, or with a staged Data tree)
StockingBake.exe --jobs <BakeJobs dir> --out <dir> --data-root "<Data dir>"

# only/except a texture path substring
StockingBake.exe ... --only "cosplay\basics\2\g_d.dds"
StockingBake.exe ... --exclude "femalehands_1.dds"

# live-replace one job's current winning source textures (backup first)
StockingBake.exe --job <bake_x.json> --out <BakeOut dir> --mo2-root <MO2 root> --swap

# restore one job, or every marker under BakeOut, from reference backups
StockingBake.exe --job <bake_x.json> --out <BakeOut dir> --mo2-root <MO2 root> --restore
StockingBake.exe --out <BakeOut dir> --mo2-root <MO2 root> --restore-all
```

Options:

- `--jobs <dir>`: process all `bake_*.json` in a directory.
- `--job <file>`: process one job (repeatable).
- `--out <dir>`: output root. Defaults to a sibling `BakeOut` directory next to
  `BakeJobs`.
- `--mo2-root <dir>`: resolve textures as `overwrite -> enabled mods (highest
priority first) -> game Data`. The active profile is read from the matching
  `ModOrganizer.ini` when `--profile` is omitted.
- `--profile <name>`: explicit MO2 profile.
- `--game-data <dir>`: explicit game Data directory with `--mo2-root`.
- `--data-root <dir>`: direct single Data directory, no MO2 resolution.
- `--only <substr>` / `--exclude <substr>`: filter target BaseColor and Normal texture paths (repeatable).
- `--preview-size <n>`: max preview dimension (default 2048).
- `--describe <file>`: write a `StockingMaterialPathReport` JSON and exit without
  baking. The report includes BaseColor and Normal texture entries, `bakeFresh`,
  `bakeFreshReason`, and shared-owner fields when applicable. The GUI uses this
  mode to populate the game-file path window.
- `--swap`: write the selected jobs’ baked DDS contents into the current winning
  source files in place only when the baked signature is current and preflight passes.
  The file path does not change, so a running game can see
  the new DDS on its next texture reload. The first replacement copies the original
  source to the reference backup; updating an already replaced source requires the
  target hash to match the marker.
- `--restore`: copy the reference backup back over each recorded source file.
- `--restore-all`: scan every job folder under the output directory for markers and
  restore all recorded source files from their reference backups.
- `--cpu`: disable DirectCompute compression (very slow for BC7; for debugging).

## Game-file path / replacement window

The `游戏文件与替换` window resolves every BaseColor and Normal job texture through
the same MO2 resolver used by the baker. Each equipment task is a grouped header;
each row is prefixed with `[BaseColor]` or `[Normal]` and shows the `Data`-relative
reference, the actual winning file, the provider layer, the baked DDS path and the
replacement state. A details pane shows the full paths, directory, marker path and
reference-copy path; copy/open buttons operate on the selected row.

`实时替换选中装备` writes all convertible BaseColor and Normal textures of the selected equipment group
into the **current winning source files** in place (usually the mod source file;
`game Data` if no mod provides the path). The path is not changed, so a running game
sees the new content when it reloads the texture. Before the first write, the current
source is copied to `<BakeOut>\<job>\original\<Data-relative path>` as the reference
copy. One text file `<BakeOut>\<job>\swap_markers.txt` records each replacement
(`mode=live`) with the original source, reference copy, baked DDS, both SHA-256
values, provider and timestamp.

An already live-replaced source can be updated without restoring first: as long as
its current hash matches the marker's `targetSha256`, the tool writes the new baked
contents over it and keeps the original reference backup. `恢复选中装备` and
`恢复全部原图` copy the reference backup back into the source file. The backup and
baked DDS remain in `BakeOut`.

Normal entries use the same live marker and backup layout, with their own
`texture=<Data-relative normal path>`. No separate Normal-only mode is required.

A marker whose target hash no longer matches, a changed current winner, a missing
reference backup, or a legacy overwrite-mode marker is reported as `冲突` and left
untouched. The tool does not use MO2's overwrite folder for the new live mode.

## MO2 texture resolution

`--mo2-root` mode reads the profile's `modlist.txt`, its overwrite directory, the
enabled mod folders, and optionally the base game `Data` folder. Loose files are
resolved; files inside BSA/BA2 archives are not read, and dynamic/merged outputs
must be present in overwrite or a mod folder. The job's virtual texture path is
matched against that merged layout.

Because the game and jobs are made with MO2's virtual filesystem, running the
tool through MO2 (or using a staged Data root) is the safest general option;
the built-in MO2 resolver exists so the tool can also be used directly.

## Build

From the repository root:

```powershell
cmake --preset ALL-VS2022
cmake --build --preset ALL-VS2022 --target StockingBake StockingBakeGUI
```

The executables are written to `build\ALL-VS2022\tools\StockingBake\Release\` as
`StockingBake.exe` and `StockingBakeGUI.exe`.

Dependencies: DirectXTex (vcpkg), nlohmann_json, WIC, D3D11. DirectXTex
compression is used when available; BC7 via DirectCompute on a supporting GPU is
used automatically, with a CPU fallback.

## Output manifest

`manifest.json` contains the job file, full `jobHash`, baked `bakeSignature`,
equipment/preset snapshot, texture mapping,
resolved source paths, source/output DXGI format, dimensions, mip count, alpha/AO
flags, GPU-vs-CPU compression, and any skipped/failed texture with its error.
