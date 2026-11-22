# Vortex rewrite in Crux: engine / world / game (V redesign)

Status: design 2026-11-22 (V0). Replaces ROADMAP "V Vortex adoption" (module-by-module port behind C++ seams, see
Appendix A). User direction 2026-11-22: side-by-side ground-up reimplementation of ProjectVortex in Crux; C++ Vortex =
baseline (behavior, perf, visuals), not code to transliterate; principles + goals moved during development -> rethink
pieces from the ground up; extract the engine into its own library; engine separated from the voxel game as far as
possible (general engine, no voxel / building / world-format assumptions); world moved from cubes to a smoother
faceted look -> rethink world representation, building stays core and gets better.

Paths: `PV/` = `C:/repos/ProjectVortex` (read-only here), `RH/` = `C:/repos/rhift-wt/g0` (Rhift G0 tree),
`VE/` = `C:/repos/VortexECS`. Crux paths are repo-relative. D-ids: D-V1.. (Calls, §9).

## 1. Evidence (ProjectVortex today, read 2026-11-22)

### 1.1 What it is
- C++23 multiplayer voxel RPG, Daggerfall-inspired; dedicated client + server; Vulkan extracted-frame renderer, QUIC
  (MsQuic), Flecs ECS server sim, procedural worldgen, data-driven content (`content/*.json` -> build-time codegen),
  ozz animation; Windows-primary, CMake + Ninja (`PV/.claude/CLAUDE.md` "Project").
- ~880k lines in `src/` across 36 CMake modules (§1.5). Roadmap `PV/.planning/ROADMAP.md` (3545 lines, phases up to
  76.x; milestones v1.7 Magic Crafting in progress, v1.9 Guilds / Quests / World Life, v1.10 Delves); status
  `PV/.planning/STATE.md` (PAUSED 2026-11-20, UI v1 adoption 68.9134 in flight; lane B parked at 73.081-6).
- Root `PV/CLAUDE.md` / `PV/AGENTS.md`: licensed MoCap data boundary only (no AI / ML training, no ship before pak
  hardening, `PV/docs/architecture/combat-rig.md` §7). Binds the rewrite too (D-V12).

### 1.2 Principles (current, `PV/.claude/CLAUDE.md`)
- Core value: subsystems behind clear interfaces, explicit dependency wiring (DI structs, no service locator / god
  objects); content = one authored edit, not N synced ones.
- Thread model: game / net-IO / render threads + workers; game thread builds immutable `ExtractedFrame` (handles only)
  -> mailbox -> render thread. Net events reach game only via `PumpGameThreadEvents`. Handles carry generations.
- Server authoritative; client predicts (motor parity tests), accepts corrections. Gameplay ops pure
  (`Gameplay/*Ops` over `IGameplayWorld`) + thin adapters (`PV/docs/architecture/gameplay-facade.md`).
- Content ids numeric, append-only, consistent client / server / net / save.
- Layering Core < Platform < Foundation < Simulation < World < Apps, guarded by `module_graph` ctest
  (`PV/cmake/ModuleOrder.cmake`) + `include_budget` (`PV/docs/architecture/modularity-hardening.md`).
- Formats until Playtest 1 = mismatch guards only, no upgrade code; 69.5 resets versions to 1.
- Anti-pattern named in the rules: "chunk-specific logic in the generic render thread" -> the engine split the user
  now asks for was already a stated goal, never enforced at the module level (§1.6).

### 1.3 Game goals + art direction history
- Vision (`PV/docs/vision/README.md`, user 2026-10-13): warm saturated fantasy light; "chunky but crafted blocks, no
  flat Minecraft cubes: bevels, macro variation, blended materials, normal relief"; dense dressing; composed places;
  vistas readable km away. Refs: crypt hall, city at dusk, lycan lodge, vampire castle, signature bosses.
- History, cube -> smooth faceted:
  1. v1.x: full 1 m cubes, greedy mesher, 32 px tiles. 46.5 adds per-cell shapes (slab / stair / pillar / wall, box
     tables; `PV/docs/architecture/building-shapes.md` §1-2), 46.6 fences / posts / furniture
     (`PV/docs/architecture/building-pieces.md` §2).
  2. 58.5 construction rework: thin walls / decks move onto cell faces ("face parts", option B,
     `PV/docs/architecture/construction-rework.md` §2-3, §7).
  3. 65.93 bevels + macro tint; 66.65 auto-slopes: terrain cells carve / fill half steps from a pure corner rule, built
     blocks never slope and pin neighbours (`PV/docs/architecture/terrain-auto-slopes.md` §3.1).
  4. 68.57 slope coverage (user 2026-10-29: "large areas still read as cubes", ROADMAP 68.57), 68.6 Faceted World
     (user 2026-10-27, ROADMAP 68.6): match v3 "organic voxel" characters (realistic-proportion faceted low-poly);
     style rule 64 px/m texels (D1200, `PV/docs/architecture/art-refresh-64x.md` §1), min facet 1/8 m, no smooth curves
     (curves = 3-6 flats), shading painted into texels; build / break / aim stay per 1 m cell (core pillar).
     `PV/docs/architecture/faceted-world.md` not written yet: 68.6 still unbuilt -> the rewrite can answer it from the ground up.
  5. 67.954 terrain geology (erosion, strata, faceted boulders), 68.605 stepped POM experiment, far terrain 999.24.
- Changed vs early design: cubes -> faceted organic; cells as the only unit -> cells + faces + render-only facets;
  "no freeform snapping" (46.5 header) still holds; world scale pressure (`CHUNK_Y` 512 -> 1024, distant-horizons LOD,
  `PV/docs/world-streaming-performance-plan.md` "Verdict": current shape cannot scale without a major rewrite).

### 1.4 Building today (behavior to keep, then improve)
- Lattice: 1 m cells, `BlockId` = 12-bit base + 4-bit state (`PV/docs/architecture/construction-rework.md` §1 P1);
  chunk = 16x512x16 column, sections 32 tall (`PV/docs/world-streaming-performance-plan.md` "Current Facts").
- Shapes per cell: box tables in sixteenths, shape x material split so add-a-material -> every shape
  (`PV/docs/architecture/building-shapes.md` §2); fences 1.5 high collision (`PV/docs/architecture/building-pieces.md` §2 P1).
- Face parts: wall / half wall / window / door frame / deck on the 3 owned faces of a cell, sparse per-chunk map, cap
  8192 per chunk (`PV/docs/architecture/construction-rework.md` §3 B1); decks under the plane, windows / doors merge
  with coplanar neighbours, corner posts auto (§7 items 3-4); placement on the clicked face, no yaw (§7 item 7).
- One geometry query: `CellBoxesAt` / `HasCellGeometry` / `IsWholeCell` in `PV/src/Foundation/VortexVoxelDef/public/Vortex/VoxelDef/CellGeometry.h`;
  every consumer (motor, nav, rays, outline, placement, projectiles, light, liquids) reads it (§3 B10).
- Slopes: terrain-only, render + collision from the same pure rule (`VoxelDef/AutoSlope.h`); built blocks pinned.
- Server ops: place / break with reach + LOS + clearance; not predicted (round trip), preview client-side
  (construction-rework.md §3 B7); `BlockPlaceMsg` carries hit point since protocol 30
  (`PV/src/Foundation/VortexNetProto/public/Vortex/NetProto/NetPackets.h:38`, table row `NetMessageTable.h:193`).
  Predicted edits = planned phase 72.21. Structures: JSON piece files + jigsaw assembler
  (`PV/docs/architecture/modular-structures.md` §2 S1). Client build UI: `BuildWheel.cpp`, `BuildContext.cpp`.
- Measured anchors: motor 3.33 us/tick, body box query 260 ns, section mesh ~690 us (shape-dense site, Release,
  construction-rework.md §3 B10 result); full chunk ~262 KB raw, radius 16 join ~272 MiB raw/client.

### 1.5 Modules: lines (wc of .h/.cpp/.hpp) + class
E = engine-generic, W = voxel world, G = game, M = mixed (where it mixes).

| Module | Lines | Class | Note |
|---|---:|---|---|
| Core/VortexCore | 12.5k | E | log, PCH, containers |
| Core/VortexMath | 0.3k | E | |
| Platform/VortexPlatform | 3.1k | E | window / input / OS |
| Foundation/VortexVFS | 1.4k | E | |
| Foundation/VortexAssets, VortexModelAssets | 2.4k + 4.1k | E | packs, glTF |
| Foundation/VortexGlyphRaster | 1.8k | E | |
| Foundation/VortexUIBase | 6.0k | E | |
| Foundation/VortexNetProto | 28.3k | M | framing + codec generic; message table = game + world rows (`BlockPlace`) |
| Foundation/VortexAuth | 5.1k | G | launcher auth (generic shape, game policy) |
| Foundation/VortexVisLog | 5.1k | E | |
| Foundation/VortexContent, ClientContent | 6.6k + 0.6k | M | loader generic, manifests game |
| Foundation/VortexVoxelDef | 20.3k | M | voxel (`Block.h`, `CellGeometry.h`, `AutoSlope.h`, `FaceParts.h`) + game (`Affix.h`, `Crime.h`, `Blackjack.h`, `PerkId.h`, `Lunar.h`) in one lib |
| Foundation/VortexGameDefs | 33.2k | G | |
| Simulation/VortexRHI | 0.8k | E | -> Rhift |
| Simulation/VortexRenderer | 68.5k | M | 110 of 318 files mention chunk / voxel / block; `ChunkUploadData.h`, `TerrainLook.h`, `ChunkSectionCoord` in `RenderFramePacket.h:617`; links VortexVoxelDef for `Lunar.h` (CMakeLists.txt:48) |
| Simulation/VortexPhysics | 4.2k | M | motor generic in idea, typed on `IBlockQuery::IsSolidAt` (`Physics/BlockQuery.h:28-31`), links VortexVoxelDef |
| Simulation/VortexNavigation | 5.7k | M | cell-grid nav (`NavCellCache`) |
| Simulation/VortexAI | 5.9k | G | brains |
| Simulation/VortexAnimation | 29.5k | E | ozz runtime (+ `TerrainBalance` reads cell geometry) |
| Simulation/VortexAudio | 3.6k | M | links VortexVoxelDef (per-block sounds) |
| Simulation/VortexUI, VortexDevUI | 119.7k + 4.7k | M | framework + game screens in one; links VortexVoxelDef |
| World/VortexWorldCommon | 9.6k | W | `VoxelLight.cpp`, chunk serdes, face parts + creature combat (G) |
| World/VortexWorldGen | 43.8k | W/G | field gen (W) + biomes / settlements (G) |
| World/VortexClientWorld | 65.9k | M | mesher (`ChunkMeshBuilder.cpp`), chunk mgr (W) + weather / view model / armor (G) |
| World/VortexServerWorld | 311.9k | M | chunk mgr / replicator / pacer (W) + all gameplay (G), 76 private entries |
| Apps/* (client, harness, dev panels, content tool, server) | 60.0k | G | |

Verdict: engine-generic code exists (~70-90k lines) but sits in the same layer ranks as voxel code; the layer rule
orders modules, not concerns, so Renderer / Physics / Audio / UI import VoxelDef freely. The split must be by package
with forbidden edges (§2.3), not by rank.

### 1.6 VortexECS (`VE/`)
- Standalone C++20 ECS prototype (~9.5k lines, no deps): stable component addresses, plain C++ systems, explicit
  deferred mutation, release-build diagnostics (`VE/README.md`). Own verdict: "not ready to replace Flecs" (16
  transcript cases + perf / transport gates open); real-component harness, 26-27 scenario replays.
- Reuse: design lessons + scenario transcripts, not code. Its parity harness (replay Vortex scenarios through an ECS
  backend, compare digests) is the model for §5.2.

## 2. Layers

### 2.0 Core philosophy (D-V13, user 2026-11-22)
**The game is never held back by the engine.** C++ Vortex was not built from this rule; kiln is, from day one.
- Modern engine, next-gen features as first-class paths (not retrofits): GPU-driven rendering, bindless resources,
  mesh / task shaders, hardware ray tracing, async compute, modern upscaling + frame pacing, high-core job
  scaling. Feature tiers with fallbacks, never a lowest-common-denominator design. V0b lists the matrix.
- Robust: no engine crash takes the game down silently; every engine API has a defined failure path; device lost,
  streaming stalls and bad content are handled + tested (fault injection in the parity harness).
- Performant: parity with C++ or better on every budget is a merge gate (§4.2); engine overhead per frame is
  measured and budgeted, not assumed.
- Excellent DX: fast edit-build (Crux core goal), hot reload of game code + assets, clear errors, built-in profiler
  + debug views, samples per subsystem, docs per package, the LSP as good as Crux's best.
- Escape hatches: the game can always go below an engine abstraction (raw Rhift, own passes, own jobs) without
  forking the engine. An engine limit found by the game is an engine bug.

### 2.1 Dependency direction
```
engine packages  <-  world package (voxel field, edits, meshing, streaming)  <-  game (Vortex)
      ^                                   ^
   engine samples (no voxel)          world sandbox (building demo, no RPG)
```
- Engine knows nothing of cells, blocks, chunks, faces, biomes, items. World knows nothing of RPG rules, content
  manifests, UI screens. Game knows both. Rhift is below the engine (own repo, own package).

### 2.2 Engine packages (`kiln`, D-V2 user 2026-11-22)
| Package | Contents | Crux deps (roadmap) |
|---|---|---|
| `kiln_core` | allocators (frame / arena), handles + generations, logging, config, time, profiler hooks | R5, H4 |
| `kiln_math` | vec / mat / quat on `Simd<T, N>`, fixed-point, deterministic float helpers | H7, G "Math lib" row |
| `kiln_platform` | window, input, file, clock, dylib (hot reload) | R6a / R6b, H9 |
| `kiln_jobs` | scoped jobs, frame graph of CPU tasks, main-thread rules (`MainThread<T>`) | R8 |
| `kiln_vfs` + `kiln_assets` | mounts, packs, hot reload, glTF / image / audio decode, bounded parsers | R6a, R7 (hash, compression) |
| `kiln_render` | on Rhift: extracted-frame packet, mesh pools, materials, passes via Rhift frame graph, lights, shadows, post, sky | G2-G3 |
| `kiln_physics` | collision world over shape providers, character motor, rays / sweeps, later rigid bodies | R5, H7 |
| `kiln_net` | transport (QUIC), message codec, replication channels, interest sets, prediction / rollback helpers | R9, R6 C interop |
| `kiln_audio` | mixer, voices, occlusion via physics rays | R6 C interop |
| `kiln_ui` | UI framework (Ptah if ready, D-V8), text, glyph raster | G (Ptah) |
| `kiln_anim` | skeletal runtime, pose graph (ozz-class) | H7 |
| `kiln_ecs` (optional) | world / systems / deferred mutation (VortexECS lessons); nothing else in kiln depends on it | R4, R5 (D-V7) |
| `kiln_app` | composition root helpers, thread model (game / IO / render), fixed-tick loop | R8 |

### 2.3 Generic hooks (no voxel APIs in the engine)
- Render: `MeshPool` (paged GPU geometry, caller vertex layout, cluster bounds for culling, upload budget) +
  `Drawable` records in the frame packet + custom passes registered on the Rhift frame graph. Voxel sections = pages
  in a pool the world package owns; far LOD tiles = another pool. No `ChunkSectionCoord` in the packet.
- Physics: `ShapeSource` interface the caller lends the collision world per query (per AABB); engine ships boxes, capsules, height fields,
  triangle pages; world package supplies a field source.
- Net: `ReplicationChannel` (id, reliability, ordering, bounded decode, interest key) + `InterestGrid` keyed by a
  generic 3D cell key; world registers "section snapshot" and "edit op" channels; game registers entity / chat / etc.
- Nav: `WalkableSource` (surface query) feeding a generic nav graph; world supplies it.
- Persistence: versioned record store + bounded codec; formats belong to their owner (world: sections; game: chars).
- Light: engine = clustered lights + shadow atlases + a `LightVolume` hook; flood / sky light lives in world.

```crux
// kiln_physics: the only way geometry reaches the collision world.
pub interface ShapeSource {
    fn boxes_in(self: &Self, area: Aabb, out: &mut ShapeList): void;
    fn raycast(self: &Self, ray: Ray, max_t: f32): Hit?;
}

pub struct CollisionWorld {
    statics: ArrayList<Aabb>,   // engine-owned boxes / capsules only; nothing borrowed is stored
}

// The engine never stores a world-supplied source: the caller lends it for the duration of one query / step.
pub fn CollisionWorld.sweep(self: &CollisionWorld, world: &ShapeSource, capsule: Capsule, delta: Vec3): SweepHit? {
    // queries world.boxes_in(area, ...) + own statics; the borrow ends at return
}

// strata (world package), never imported by kiln: a ref struct may borrow, so it lives in a caller local per tick.
pub ref struct FieldShapes impl ShapeSource { field: &WorldField, }
fn FieldShapes.boxes_in(self: &FieldShapes, area: Aabb, out: &mut ShapeList): void { /* cells + parts + surface */ }
fn FieldShapes.raycast(self: &FieldShapes, ray: Ray, max_t: f32): Hit? { return self.field.dda_surface(ray, max_t); }

// game tick: let shapes = FieldShapes { field: &world.field }; physics.sweep(&shapes, cap, d);
```
(Legal under spec §6 "Borrowed structs": the borrowing type is a `ref struct` held in a local, the engine receives
`&ShapeSource` per call, and nothing borrowed enters an `ArrayList` / owned container. Several world sources: the world
package composes them into one aggregate `ref struct` source. A registry of long-lived sources, if wanted later, needs
an owned interface value over a `Handle<WorldField>` that resolves through a store the engine hands in per query.
Needs `&ShapeSource` (interface borrow as a parameter) to work. Gap -> §6.3.)

### 2.4 Repo layout options
| Option | Shape | Pro | Con |
|---|---|---|---|
| A monorepo | `C:/repos/vortex-crux`: `kiln/*`, `strata/`, `vortex/*`, `samples/*` as path packages, one lock | one change across layers, one CI, atomic API moves | engine reuse by others needs a later extract |
| B three repos | `kiln` repo, `strata` repo, `vortex` repo (git deps) | hard boundary by construction | cross-repo changes in lockstep; Git deps not implemented (spec §18 "Git sources later") |
| C engine in Rhift repo | Rhift + kiln together | fewer repos | mixes GPU layer (general, shipped alone) with engine policy |

Recommend A now (D-V1): boundaries enforced by package manifests (§2.5), extract kiln to its own repo when a second
game or Git dependencies exist. Rhift stays its own repo, consumed as a path / Git package.

### 2.5 Enforcing the line
1. Package graph: each package lists its deps in `crux.toml`; an import of an undeclared package fails to resolve
   (spec §18 "Package declarations and identity": dependency keys are explicit import aliases). kiln manifests never
   list `strata` / `vortex`.
2. `scripts/layer_check` in the vortex repo: allowlist of edges per package (engine -> engine / Rhift / std only),
   reads `crux.lock`; CI fails on a new edge.
3. Engine samples build + run in CI: `samples/orbit` (glTF scene, free camera, physics boxes, replicated props on a
   local server, UI panel) and `samples/terrain_hf` (height-field terrain via the generic hooks). Neither may depend
   on strata; if a feature needs voxel code to demo, the hook is wrong.
4. API review: `crux api --format json` snapshot per kiln package; public names containing chunk / voxel / block /
   cell / biome flagged by the check (soft, reviewed).
5. World sandbox `samples/build_sandbox` (strata on kiln, no RPG) proves strata is reusable and gives the building
   prototype a home without game code.

## 3. World rethink (smooth faceted, building core)

Requirements (from §1.3-1.4): 1 m cell aim / place / break stays exact; faceted look (flat facets >= 1/8 m, no smooth
curves, painted texels at 64 px/m); terrain reads organic, constructions read crafted; server authoritative +
client prediction of edits; scale to 1024 tall + far vistas; deterministic server / client collision.

### 3.1 Options
| | A cells + shapes + slopes (C++ evolved) | B density field + surface nets | C density field + dual contouring | D hybrid: terrain field + building lattice | E micro-voxels (1/8 m SVO) |
|---|---|---|---|---|---|
| Data | `BlockId` per cell + face parts | i8 density per lattice vertex + u16 material per cell | B + Hermite normals per edge | B for natural matter; cells + face parts + shaped pieces for built | 8^3 subcells per cell, octree / bricks |
| Look | cubes + carved half steps; facets via jitter (68.6 plan) | smooth-ish; facets by flat shading + vertex quantize to 1/8 m | sharp + smooth features, faceted naturally | organic terrain + crisp masonry; exact style rule fit | finest, "1/8 m facet" literal |
| Edit semantics | place / break cell, shapes per cell | brushes snapped to cells (add / carve cube, ramp, round); material paint | same, sharper cuts | terrain: cell-snapped brushes; built: today's pieces on cells + faces | subcell sculpt; cell snapping by tool |
| Undo | inverse cell set | prior density of touched vertices (bounded brush) | same | same per channel | heavy (512x data) |
| Net cost | full section ~32 KB raw, edits tiny | section: 33^3 i8 + materials; uniform sections 1 byte; edits = ops (~16 B) | + normals (2-3x B) | B for terrain + sparse parts list | 512x cells; brick compress, still largest |
| Stream + LOD | cubes LOD easy; far = cubes | octree downsample of density; seams via skirts / transvoxel | DC LOD natural (octree collapse) | B LOD for terrain; built pieces -> impostor / box LOD | octree LOD natural |
| Physics | per-cell boxes, exact, cheap | capsule vs field (trilinear i8, integer math) | QEF surface vs collision mismatch risk | field for terrain + boxes for pieces (one `ShapeSource`) | voxel boxes, many |
| Mesh cost | greedy ~690 us / section (C++) | 1 vertex / surface cell, cheap, SIMD-friendly | QEF solve per cell (3x3), costlier | B + piece box emit | high (subcell faces) |
| Determinism | trivial | integer field, deterministic meshing | QEF float solve -> per-platform drift risk (render only OK) | B + A | integer, fine |
| Building core | yes (today) | weak for walls / windows / doors (brushes only) | better, still no doors / windows as parts | yes: keeps face parts, shapes, structures; terrain gets smooth | needs a new building UX |
| Crux needs | R5 | R5, H7 (field ops), R8 (mesh jobs) | + small linear algebra (kiln_math) | B | R5 collections at scale, H7 |

### 3.2 Recommendation (D-V4): D hybrid, B-style terrain meshing with quantized facets
- Two channels in one section: natural matter = density field + material (terrain, rock, dirt, sand, snow, ore);
  built matter = cell pieces (shape x material) + face parts, as today's model, cleaned up. Cells stay the unit of
  aim, place, break and ownership in both channels.
- Terrain meshing: surface nets over the i8 field, vertex snapped to a 1/8 m grid inside its cell, flat-shaded
  triangles (per-face normals) -> faceted organic surface by construction; matches "min facet 1/8 m, no curves".
  Material blend by per-cell material + painted texels; triplanar on 64 px/m atlas. DC stays as experiment X2 if
  sharp cliffs / cut edges read weak.
- Breaking a terrain cell = carve brush (unit cube in the field, corners set to "outside"); placing terrain = add
  brush; shape tools (ramp, round, flatten) = brushes with cell-snapped extents. The mesh is a function of the field
  -> no slope rule, no pins, no skirts (today's §3.1 complexity goes away); built pieces still meet terrain at exact
  cell faces (terrain carve under a piece is pinned to the cell plane).
- Built matter: shape tables + face parts rewritten on one `CellGeometry` source (C++ B10 seam lesson), chamfered
  piece meshes from authored kits (68.6 candidates 2-3) instead of box-only geometry.
- Why D: keeps every building behavior players have (cells, faces, structures, snapping, doors / windows), drops
  the cube read of terrain at the root instead of patching it (slopes, coverage, facet jitter = 3 C++ phases), and
  keeps collision deterministic (integer field + boxes). B alone loses architecture; C adds float QEF drift; E costs
  512x data for a look B already gets with 1/8 m quantized vertices.

### 3.3 Storage, streaming, replication
- Sections 32^3 keyed (sx, sy, sz) (C++ plan "Split World Units" + "Sparse Section Storage"); per section: density
  lattice (33^3 i8, shared border), material palette + indices, piece palette + indices, sparse face-part map (bounded
  count), revision. Uniform sections stored as one value.
- Server: authoritative field; edits as ops (`brush`, `piece_place`, `part_place`, ... with cell coords) applied in
  tick order; op log per section for deltas + undo. Client predicts ops locally (rollback on reject), remeshes the
  touched sections + border neighbours.
- Wire: section snapshot (compressed) on interest enter, op stream after; LOD tiles for far range (C++ plan §8
  "Distant Horizons-Style Renderer"). Budget targets vs C++ (§5.3): bytes / section, join bytes radius 16.
- Undo: per-player bounded ring of inverse ops (prior field values of the brush box, prior pieces / parts).

### 3.4 Prototype experiments (decide by measurement, vs C++ baseline)
| Id | Question | Measure | Pass |
|---|---|---|---|
| X1 | surface nets + 1/8 m snap reads faceted, not blobby | mesh dumps (OBJ) of 3 C++ worldgen sites seeded identically, Blender shots vs vision refs + v3 chars | user look call |
| X2 | SN vs DC vs C++ greedy cubes | us / section, tris / section, Release, same sites | SN <= C++ ~690 us; tris within 1.5x |
| X3 | capsule vs field collision cost + determinism | motor us / tick vs C++ 3.33 us; digest equal Win x64 vs Linux x64 | <= 1.2x C++, digests equal |
| X4 | edit latency | op -> remesh 1 + 26 neighbours -> visible | <= 1 frame at 60 Hz on worker pool |
| X5 | bytes | compressed section, radius-16 join, op stream for a 10 min build session | <= C++ (`ChunkDataMsg` raw / LZ4) |
| X6 | LOD seams + far tiles | crack count, mesh cost per LOD | 0 cracks visible at tour shots |

## 4. Rewrite strategy

### 4.1 Side-by-side
- New repo (D-V1) builds a Crux Vortex next to the C++ tree. C++ Vortex is never linked; it is read for behavior,
  scenarios, content and numbers. No module seams, no C ABI to the C++ code (the old plan's cost).
- Content data (`content/*.json`, glTF, textures, audio) is reused as data through Crux loaders; numeric ids keep the
  append-only rule. Licensed animation data keeps its rules (D-V12).

### 4.2 Parity harness
- Scenarios: `PV/scenarios/` has 11 `.scn.json` (creatures 5, items 1, world 5: `break_block`, `door_open`,
  `doors_probe`, `traps_probe`, `void_shaft`). The Crux harness reads the same files; results compare as digests (sim
  determinism, VortexECS replay model §1.6).
- Golden frames: fixed camera tours (C++ `tools/measurement/live_terrain.py` framings + vision framings) rendered by
  both; compared by eye for rethought areas (world look), by image diff for kept ones (UI, sky, post).
- **Perf rule (user 2026-11-22, hard gate): every budget at parity with C++ or better.** A step that regresses any
  budget vs the C++ baseline does not merge; fix or measure-and-explain first (paired A/B, same box).
- Perf budgets vs C++ on the same box (memory shared-bench-host rules): frame ms p50 / p95, server tick headroom,
  chunk / section gen p99, mesh us / section, motor us / tick, join bytes, memory.
- Rules unit parity: combat / progression / crafting formulas tested with the C++ tests' expected values.

### 4.3 Keep vs rethink
- Keep behavior-identical: content rules (combat, stats, perks, crafting, loot, economy), id stability, server
  authority + prediction, thread / extracted-frame contract, DI + pure ops principle, building UX (cells, faces,
  structures), security posture (bounded decode, launcher auth rules).
- Rethink: world representation (§3), engine / world / game split (§2), renderer on Rhift (frame graph, mesh pools,
  GPU-driven culling per `PV/docs/architecture/voxel-lod-chain.md`), streaming + LOD, net protocol + save formats
  (fresh v1), UI on the engine UI framework, ECS vs plain systems (D-V7), hot reload of game module.

### 4.4 Ordering
1. Design + world prototype (headless): X1-X6 in Crux, mesh dumps to OBJ, no GPU. Needs R5 (collections), L; better
   numbers after H7. Could start before G4 / G1; user chose after G4 (D-V6).
2. Engine vertical slice: window + input + clock + Rhift device + camera + glTF scene (`samples/orbit`). Needs R6a,
   H9 (Win32 / COM), G2 (Rhift core as a Crux package; G4's C ABI is for C hosts and not needed by kiln).
3. Engine breadth: jobs (R8), physics + motor, net (R9 + QUIC wrap), audio, UI (Ptah or kiln_ui), assets / VFS.
4. World layer: field + meshing on the GPU path, streaming, building ops single-player (`samples/build_sandbox`).
5. World multiplayer: replication channels, prediction, persistence.
6. Game: content loaders + character + motor parity scenarios first, then systems by C++ phase order; each game
   system gets its own short design doc at its step 0.

### 4.5 Crux milestone dependencies
| Need | Crux | Used by |
|---|---|---|
| collections, owned text, allocators | R5 | everything |
| C interop, OS layer | R6a / R6b | platform, msquic, audio libs, zstd / lz4 |
| statics, atomics | H4 | jobs, handles, profiler |
| SIMD | H7 | math, field ops, meshing, culling |
| freestanding / native interop | H8 / H9 | Win32 / COM window, D3D12 via Rhift |
| threads + scoped jobs | R8 | meshing / gen workers, render thread |
| async + networking | R9 | net IO thread, QUIC |
| Rhift core | G1-G2 (G3 parity before visual goldens) | renderer |
| game ergonomics (interior mutability, `MainThread<T>`) | GE, R8 | game systems (`docs/architecture/game-ergonomics.md`) |

## 5. Steps (each one session; check per step)
- [x] V0 This doc + ROADMAP V replaced. Check: `python -I scripts/check_doc_links.py` exit 0.
- [ ] V0b Next-gen feature matrix (D-V13): per feature (GPU-driven, bindless, mesh shaders, RT, async compute,
      upscaling, VRS, sparse / virtual textures, job scaling) -> tier, fallback, kiln package, Rhift requirement;
      cross-check the Rhift design + G roadmap and add missing Rhift rows; DX plan (hot reload, profiler, debug
      views); robustness plan (fault injection). Check: every feature has an owner row in ROADMAP G or V.
- [ ] V1 Repo skeleton (after user calls D-V1 / D-V2 / D-V3): packages `kiln_core`, `kiln_math`, `strata`,
      `vortex`, `samples/orbit` as empty path packages; `layer_check` + CI edge allowlist. Check: forbidden edge
      (kiln -> strata import) fails `crux check`; layer_check red on a planted edge.
- [ ] V2 Field core (headless, after G4 per D-V6): section type, i8 density, palettes, brushes (add / carve cube, ramp),
      op apply + inverse. Check: example tests: carve then undo = identical section digest.
- [ ] V3 X1 + X2 meshing bake-off: surface nets + 1/8 m snap, DC variant, OBJ dump; C++ sites exported once by a
      read-only harness run the user approves (or from saved C++ worldgen goldens). Check: table of us / tris per
      site + shots for user look call (D-V4 confirm).
- [ ] V4 X3 collision: `ShapeSource` for field + pieces, capsule motor subset (walk, step, slope), Win / Linux digest.
      Check: digests equal, us / tick vs C++ 3.33.
- [ ] V5 X4-X6: edit latency (CPU), bytes per section / join / op stream, LOD seams. Check: numbers vs §3.4 pass
      column; record in Implementation notes; recommend final representation.
- [ ] V6 Built matter: shape tables + face parts on one `CellGeometry` source, port of C++ rules (window / door merge,
      corner posts, deck under plane, fence collision 1.5). Check: cases from `PV/docs/architecture/building-shapes.md` §6 /
      `PV/docs/architecture/construction-rework.md` §6 verification lists pass.
- [ ] V7 Engine slice 1 (after R6a + H9 + G2): `kiln_platform` window / input / clock, Rhift device + swapchain, clear
      + camera. Check: `samples/orbit` opens a window, 0 validation errors, frame ms logged.
- [ ] V8 Engine slice 2: `kiln_render` mesh pool + drawables + glTF scene + sky / sun light. Check: golden frame of
      orbit sample stable across runs; no strata in its lock.
- [ ] V9 World on GPU: strata section pages in a kiln mesh pool, streaming ring around camera (single-player).
      Check: tour golden vs C++ framing (look review), frame ms vs C++ on the same site.
- [ ] V10 Build sandbox: aim / outline / place / break / shape / undo for terrain + pieces + parts, client only.
      Check: scenario `break_block` equivalent passes; edit -> visible <= 1 frame.
- [ ] V11+ Engine breadth + multiplayer + game: one phase per area (jobs, physics, net, audio, UI, persistence, game
      systems), each with its own design doc + step list, slotted when V10 lands (ROADMAP V rows added then).

## 6. File map, verification, risks

### 6.1 File map
- This repo: `docs/architecture/vortex-rewrite.md` (this), ROADMAP V section, `docs/hardening-debt.md` rows only if a
  later step skips checks.
- New Vortex repo (D-V1 default): `crux.toml` workspace-like root (or one manifest per package until workspaces
  land), `kiln/<pkg>/`, `strata/`, `vortex/{shared,server,client}/`, `samples/{orbit,terrain_hf,build_sandbox}/`,
  `scenarios/` (copied from C++ with source rev noted), `tools/parity/` (digest + golden compare), `docs/`.
- C++ Vortex: unchanged (read-only, baseline).

### 6.2 Verification plan
- Per step: its check (§5). Per layer: kiln samples + layer_check in CI; strata sandbox tests; game scenario digests.
- Perf vs C++: same box, paired runs, CPU time (shared host rules), numbers in this doc's Implementation notes.
- Visual: tour goldens for kept looks, user look calls for rethought looks (max 2-3 shots per step).
- Security (net / save / asset parsing): bounded decode at every trust boundary, fuzzed, as C++ rules require.

### 6.3 Crux gaps found (-> roadmap items)
- Package-internal visibility: only `pub` vs module-private (spec §4 "A declaration is private to its module unless
  prefixed pub") -> engine helpers shared by two modules of one package must be fully `pub`. Want `pub(package)` or
  equivalent. Owner: R4 / L or a package step.
- Workspaces: "Workspace support can be staged beyond the minimal local model" (spec §18) -> a multi-package repo
  needs one lock + one build over many path packages.
- Git dependencies (spec §18 "Git sources later") -> needed for option B / C layouts and consuming Rhift by rev.
- Borrowed-state plugin hooks (§2.3): a world source points into world data, but spec §6 "Borrowed structs" bans
  borrowed fields in ordinary structs and `ref struct` values in `ArrayList` / owned containers, so an engine-owned
  registry of such sources has no legal spelling. v1 = lend per query (`&ShapeSource` parameter, `ref struct` source
  in a caller local). Registry form needs owned interface values (`Holder<I>`) plus a non-borrow way to reach world
  data (handle + store passed per query), or `ref struct` in containers -> R4d / R5 check.
- QUIC: R9 lists sockets / TLS / HTTP, not QUIC -> add msquic (or ngtcp2) wrap to R9 or R7 when kiln_net starts.
- Package API snapshot (`crux api --format json`, spec §18 reserved command) -> needed for §2.5 item 4.

### 6.4 Risks
- Scope: ~880k lines of C++ behavior; mitigated by vertical slices, content-as-data reuse, game systems re-designed
  only where principles changed.
- Moving baseline: resolved, C++ frozen (D-V5, user 2026-11-22).
- Crux readiness: engine slice waits on R6a + H9 + G2; prototype only on R5. Wrong order -> idle lane.
- Look risk: surface nets may read blobby; X1 / X2 decide before V6; fallback A (C++ model) stays possible.
- Determinism across Win / Linux for field collision (X3) and float animation (later).
- Engine boundary erosion under deadline pressure: layer_check + non-voxel samples in CI from V1 on.

## 7. Implementation notes
- V0 (2026-11-22): evidence from `PV/` read-only (docs, module line counts via wc, no build). Module classes in §1.5
  are by file names + CMake links, not a full include graph; V1 re-checks with `PV/cmake/ModuleOrder.cmake` data if
  the split needs finer cuts.

## 8. Appendix A: Superseded plan (ROADMAP V, user 2026-11-20)
ProjectVortex modules -> Crux, one leaf at a time behind its existing C++ seam; C++ module stays the reference until
golden / differential checks show 0 diffs; swap behind a build flag; perf vs C++ on Vortex scenarios.
- V0 design doc: dependency graph per candidate, C ABI seam per module, CMake integration of a Crux library, mixed
  debug info, verification per module.
- V1 pilot `VortexGlyphRaster` (~1.8k, pixel-exact golden; R6 C interop, H3, R5 buffers). V2 `VortexVFS` (~1.4k).
  V3 `VortexNetProto` (~28k, differential fuzz, flag swap; H4 / R8). V4 `VortexWorldGen` (~44k, golden by seed;
  H7). V5 `VortexAI` + `VortexNavigation`, then `VortexPhysics`. V6 `VortexRHI` = Rhift via C ABI, then
  `VortexRenderer` (~69k) onto Rhift pass by pass.
- Avoid early: `VortexMath` / `VortexVoxelDef` (inlining across the language boundary), `VortexServerWorld` (~312k),
  `VortexUI` (~119k), `VortexClientWorld` last.
- Why superseded: user 2026-11-22 (ground-up rewrite, engine split, world rethink); the seam port would preserve the
  mixed module boundaries (§1.5) and the cube-era world model the rewrite replaces.

## 9. Calls (user review; [L] = needs your decision, default = recommendation)

- **D-V1 [L] Repo layout.** **User 2026-11-22: default accepted.** Default: one new repository (working path `C:/repos/vortex-crux`) holding the engine
  packages, the world package, the game and the samples as separate Crux path packages, with the boundary enforced by
  manifests and a CI edge check. Rhift stays in its own repository. The engine moves to its own repository later,
  when a second game or Git dependencies exist. Alternatives: three repositories now (strongest boundary, costly
  lockstep changes, needs Git dependencies), or engine inside the Rhift repository (not recommended).
- **D-V2 [L] Engine name.** **User 2026-11-22: `kiln`.** Default working name `kiln` (fits cairn / crux / rhift; no voxel meaning). Any name
  works; it only has to say nothing about voxels or Vortex.
- **D-V3 [L] Where the voxel world lives.** **User 2026-11-22: default accepted** (`strata` package). Default: its own reusable package (`strata`) between engine and game,
  with a building sandbox sample that uses no RPG code. Alternative: inside the game (simpler, but then the world tech
  cannot serve another project and the game/world line blurs again).
- **D-V4 [L] World representation.** **User 2026-11-22: hybrid accepted** (still confirmed by X1-X6 + look review). Default: hybrid (§3.2) - natural terrain as a density field meshed with
  surface nets snapped to 1/8 m facets, built matter as today's cell pieces and face parts; 1 m cells stay the unit of
  aim, place and break. Confirmed or changed after experiments X1-X6 (steps V3-V5), with a look review by you.
- **D-V5 [L] C++ Vortex during the rewrite.** **User 2026-11-22: freeze C++ fully** (stable parity baseline; no C++ phases during the rewrite). Default was: keep developing C++ Vortex for content and gameplay (it stays
  the playable baseline and the parity target), but pause its world-representation phases (68.54 mesher emitters,
  68.57 slope coverage, 68.6 faceted world, the world-streaming rewrite) so that work is not done twice.
  Alternatives: freeze C++ entirely (stable baseline, no playable progress), or continue everything (moving target).
- **D-V6 [L] Start point.** **User 2026-11-22: after G4 as before** (all of V2+ waits for G4 full Rhift; design doc now). Default was: design now (this doc); headless world prototype (V2-V6) as soon as R5
  collections land, before G1 / G4; engine slice (V7+) after R6a + H9 + G2. This moves V ahead of the old "after G4"
  slot (proposal in ROADMAP Order, pending your call).
- **D-V7 [L] ECS.** **User 2026-11-22: default accepted** (optional `kiln_ecs`). Default: an optional engine ECS package designed from VortexECS's lessons (stable addresses,
  explicit deferred mutation, release diagnostics); the rest of the engine never depends on it, and the game decides
  per system. Alternative: no ECS, plain data-oriented systems only.
- **D-V8 [L] UI framework.** **User 2026-11-22: Ptah** (engine UI framework; Ptah resumes before the V UI steps). Default: Ptah (the paused Rhift-based UI toolkit) as the engine UI framework once it is
  usable; game screens live in the game. Alternative: a smaller engine UI written for kiln first.
- **D-V9 Net transport.** Default: QUIC through a wrapped C library (msquic as today), behind `kiln_net` channels; a
  roadmap item adds the wrap to R9.
- **D-V10 Content data.** Default: reuse C++ Vortex content files and their numeric ids as they are, read by new
  Crux loaders, so rules can be checked for parity.
- **D-V11 Save / protocol formats.** Default: fresh v1 formats in the rewrite, no compatibility with C++ saves or
  the C++ wire protocol.
- **D-V12 Licensed animation data.** Default: the C++ project's rules carry over unchanged (no AI / ML training on the
  clips, no shipping before pak hardening).
