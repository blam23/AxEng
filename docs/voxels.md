# Voxels

`src/axeng/core/voxel/` stores and meshes voxel chunks. It is generic: a block is a 16-bit id, and what each id
looks like is the application's choice.

## Chunks (`voxel_chunk.h`)

- **Size and indexing:** a chunk is 32x32x32 voxels. `voxel_index(x, y, z)` puts x fastest, then z, then y. Id 0
  (`empty_block`) is air.
- **Palette compression:**
  - Each voxel stores an index into the chunk's palette, 0, 1, 2, 4, 8 or 16 bits wide. Widths divide 64, so no index
    straddles a word.
  - `set` grows the palette and widens the indices as needed. `palette()` lists the blocks a chunk may hold (a cheap
    "could it contain" check).
  - `compact()` drops unused entries and narrows them again, keeping the entries' order.
- **Deterministic** (no floating point, no unordered containers), so simulations can own chunks:
  - `content_hash()` is a sum of per-voxel hashes, updated on every `set`. It depends only on which block is where,
    not on the palette's layout or the history of edits, so lockstep peers can compare chunks cheaply.
  - `write` / `read` serialise the palette and packed indices, little-endian. `read` refuses truncated or
    inconsistent data, and leaves the chunk empty.
  - `copy_from` builds the palette in first-appearance order.

## Meshing (`voxel_mesher.h`)

- **Input:** `gather_padded` builds the chunk plus a one-voxel border from its 26 neighbours. A missing neighbour reads
  as a given block, air by default. `mesh_chunk` then turns that into quads.
- **Face rules:** a face is emitted where a visible block meets a non-opaque one.
  - Faces between two translucent blocks of the same `translucentGroup` are dropped, so there are no faces inside a
    body of water.
  - Opaque faces and translucent faces go to separate lists.
- **Ambient occlusion:** baked per corner from the three voxels around it in the layer the face looks into. The
  values run 0..3.
- **Greedy merging:** within each slice, faces with the same texture layer, ambient occlusion and translucency merge
  into rectangles of up to 32x32.
- **`VoxelQuad`:** 8 bytes, holding the position, size, face, the four corners' occlusion and the texture layer (bit
  layout in the header). The voxel renderer expands these on the GPU (see [3d.md](3d.md)).
- **Light (optional):** with a `PaddedLight` (per voxel `VoxelLight`: block light red, green, blue and sky light, 4 bits
  each), each face corner gets the average of the open voxels round it in the face's layer (smooth lighting), stored
  per quad in `VoxelMesh::opaqueLight` / `translucentLight` (`VoxelQuadLight`), and faces only merge where their light
  matches. The application computes the light (a flood fill, say).
- **Traced light (optional):** a flood fill's block light has no direction or shadows, so the far side of a block is
  lit almost as brightly as the side facing a light. Meshing with a `PaddedLight` and a `TracedLight` (light-emitting
  voxels and an occluder grid extending `margin` voxels round the chunk) traces 3D DDA rays from each open voxel in
  front of a face towards up to `maxLights` strongest nearby lights, weighting each by Euclidean falloff and facing
  angle, while keeping `ambient` of the flood-filled block light's brightness for bounced light in shadowed and
  away-facing areas. Corners average the linear RGB of the open voxels round them before quantising, so faces meet
  smoothly and sky light is untouched. Chunks with no nearby sources skip tracing entirely.
- **Shapes:** `BlockAppearance::shape` is `Cube` or `Cross`. A cross block emits four unmerged quads (two diagonal
  planes, `Face::CrossA` / `CrossB`, each drawn from both sides, the back side marked by the quad's `flipped` bit). It
  is never culled against its neighbours and hides nothing.
- **Sway:** `BlockAppearance::sway` (`None`, `Tip`, `Canopy`) is packed into the quad. Swaying faces never merge.
  The GPU moves their vertices by a smooth function of world position and time (`SceneEnvironment::wind`, see
  [3d.md](3d.md)), so shared vertices move together. `VoxelRenderer::draw(..., sway)` turns it off for meshes drawn
  scaled or rigid, and pads culling bounds when it is on.
- **Partly filled cubes and liquids:** `BlockAppearance::topHeight` (1..15 sixteenths, 0 for a whole cube) lowers a
  block's top, for shallow liquids; the top is whole again under a block of the same non-zero translucent group. With
  `liquid`, the top is smoothed: each top corner sits at the average top of the voxels of that liquid round the corner
  (whole if any of them has the liquid above; right down if any is empty with the liquid just below it, so liquid
  running off an edge slopes down to meet the lower surface), so neighbours share their edges, the surface slopes
  evenly between levels and no faces are drawn between voxels of one liquid. A lowered top shows even under an opaque
  block, and a face brought right down is left out. Such faces are packed with `VoxelQuad::pack_lowered`: one voxel,
  no sway, and four corner insets (fifteenths, so a corner can come right down) in the size and sway bits, which the
  GPU subtracts from each corner's height.
- **Determinism:** the same input always gives the same quads in the same order.

## Downsampling (`voxel_downsample.h`)

`downsample(chunk, factor, counts, threshold)` sums a chunk up in cubes of `factor` voxels a side (2 to 32), for drawing
real voxels far away (distant levels of detail built from what is really there, not from a heightfield). `counts[id]` is
each block's weight (0: it does not count; the caller decides, for example only solid visible blocks). Once at least
`threshold` of a cube's voxels count, it holds the block of the greatest total weight (the lowest id winning a tie), so a
heavier weight lets a few voxels of something small but important, such as a light, win their cube. A low threshold keeps thin
features: with a factor of 2 and a threshold of 2, a column one voxel thick survives; a threshold of `factor * factor`
(one layer's worth) keeps walls and towers but drops single posts at coarse factors. Uniform chunks take a fast path.
Pure and deterministic.

## Tests

`src/tests/core/test_voxel.cpp` covers:
- palette growth and random edits
- hash independence from history
- compaction
- serialisation round trips and malformed data
- single blocks, full chunks and occlusion
- translucent groups
- neighbour borders
- determinism
- light averaged round corners, and merging only where light matches
- traced light: faces turned away dim to the ambient bounce, pillars cast shadows on the floor behind them, and
  opposite coloured lights stay separate
- downsampling: commonest counted block, thresholds, uniform chunks and thin columns
