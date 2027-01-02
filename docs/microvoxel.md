# Microvoxels

`src/axeng/core/microvoxel/` stores and path traces worlds of very small voxels, with rigid voxel parts moving through
them. It suits scenes seen from a distance of tens of metres with voxels a few centimetres across. For worlds of large
blocks seen to the horizon, use the meshed renderer in [voxels.md](voxels.md) and [3d.md](3d.md).

## Volume (`brick_volume.h`)

- `BrickVolume` is a bounded box of voxels, each an 8-bit material (0 is empty), stored as 8x8x8 bricks. Empty bricks and
  bricks of one material need only their grid entry.
- `set`, `fill` and `carve` edit it. `carve` removes a ball: a material goes where
  `power * (1 - (distance / radius)^2)` is at least its hardness, and hardness 255 never breaks.
- It is integer only, and depends only on the edits and their order, so lockstep simulations can own one.
  `content_hash` depends only on the content.
- `dirty(follower)` lists the bricks changed since that follower last cleared its list. There are two: the renderer is
  follower 0, which leaves 1 for the volume's owner.
- `read_brick` / `write_brick` handle whole bricks, which is far quicker than voxel by voxel for large edits.
  `brick_hash` lets an owner keep a running hash from the changed bricks alone.
- `write` / `read` turn the volume into bytes and back. The same content always gives the same bytes, and `read` refuses
  damaged data.

## Renderer (`microvoxel_renderer.h`)

```cpp
m_renderer.init(window.device(), window.queue());
m_renderer.set_material(1, { .colour = { 0.3f, 0.3f, 0.3f } });
m_renderer.set_volume(&m_volume);
window.get_scene_underlay_event_handler().subscribe([this](const ax::WindowSceneUnderlayEvent& event)
{
	m_renderer.view() = { .position = ..., .forward = ..., .verticalFov = 0.42f };	// in voxels
	m_renderer.encode(event.encoder, { event.target, event.format, event.sampleCount, event.width, event.height },
		[&event](const char* pass) { return event.window.frame_pass_timing(pass); });
});
```

Lengths are in voxels, except where a setting says metres (`Settings::voxelsPerMetre` relates them).

**Light belongs to voxel faces, not pixels.** Every visible face, of the volume or of a part, has an entry in a table
keyed by its voxel and side. Rays are traced from faces, and what they gather is kept in the entry. There are far fewer
faces than pixels, and the light neither smears nor starts again as the view moves.

### A frame
1. **Mover grid:** parts are marked in a coarse grid (about 12.5 cm a cell, 320x64x320) round where the view meets the
   ground, so they block and bounce light at a cost that hardly depends on how many there are.
2. **Parts:** a box each, with a trace through the part's voxels in the fragment shader.
3. **World rays:** one a pixel through the volume, stopping at the parts.
4. **Collect:** the faces seen are found or added in the table and listed.
5. **Light rays**, for each listed face: one to the sun, one bounce (and from what it hits to the sun), and up to two to
   lights.
6. **Filter:** two passes over neighbouring faces of the same plane.
7. **Fog**, at a quarter of the resolution, then the picture, temporal anti-aliasing, tilt-shift if there is any, bloom and tone mapping.

### Lights
A `PointLight` costs little: each face adds up the unshadowed light of every light in its 2 m cell exactly, and traces
rays only to find what *share* of it arrives. The share is what is averaged over frames, so a light that flashes shows in
the same frame. The shadow of a moving light trails by a few frames. A cell holds 31 lights; later ones are left out, so
list the most important first.

### Parts
- `Part::transform` is a rotation and a translation, with a scale along the model's own axes if wanted: a model may be
  drawn finer than the world's voxels, or stretched to fit.
- `Material::gloss` gives a part's voxels highlights, and `Material::metal` makes them mirror in their own colour: the
  sky, the lights and a lamp over the viewer's shoulder. Both bend the flat faces towards the way the model's surface
  runs. `Material::pulse` makes any material's glow swell and fade.
- A part keeps its light under its place in `parts()`. Keep places stable, and change `generation` when one is reused.
- Set `castsShadow` to false for a part that stands for a light, or it blocks its own.
- Models are at most 64 voxels a side. `remove_model` frees one's number and space for a later `add_model`; only new
  models are uploaded.

### Particles
`add_particles` throws loose voxels into the picture: chips, sparks, dust. They fall, bounce off the volume, slide and
shrink away on the GPU, up to 65,536 at once, and are lit like any other surface. Nothing can ask where they went, so
they suit only what does not matter to the application. Set `Settings::frameSeconds` to the frame's length. They do not
cast shadows or meet parts. `weight` says how much gravity one feels, below 0 rising, and `drag` how soon it is slowed.

### Marks
`Renderer::marks()` paints areas on the volume's surfaces: circles, rings, cones and lines, each with an edge, a tint and a
fill that grows from 0 to 1. Fill it again every frame. Marks go on after lighting, fog and exposure, so they look the same
in the dark and under any number of lights, and they follow the ground wherever it has been broken. `Hatched` tells one
kind from another without colour, `Glow` is soft light with no edge, and `Dashed` is a turning broken edge. Walls take
them faintly; parts and particles do not. They cost a list for each 2 m square, 23 marks at most.

### Groups and styles
Parts with the same `group` are one figure. Its `style` picks an entry of `Settings::styles`: a line round the figure as a
whole (never between its own parts), a lift to the light it gets, and a little light of its own colour, so that it can be
told from its neighbours and from the ground in any light. Style 0 is plain.

### Bounced light
Each face follows one bounce a frame and keeps the average. A surface in the picture gives back what it looks like, so light
goes on bouncing between those; one that is not is lit there and then by the sun or by one of the lights near it, picked in
proportion to what it gives. Where a cell's lights change quickly, faces remember less, so a flash is seen to bounce.
`Settings::indirect` scales what arrives by bouncing.

### Shining and wet surfaces
- `Material::gloss` mirrors what is round a surface of the volume with one ray a pixel: surfaces in the picture as they look,
  others by their colour alone, and the sky. Lights show in it as glints. It costs only the pixels that show it. Nothing is
  see-through.
- Parts are mirrored by following the ray through the picture, in steps. That suits a view that looks down: a ray off the
  ground goes up and away from the viewer and meets sides that face the view. What the picture hides is not mirrored.
- `Material::ripple` makes the top of a material water: waves with crests, `shallows` for its colour near whatever stands in it, light
  gathered on the bed there, and foam that laps at its edges and, when it is rough, breaks on the crests. `Settings::current` is the way it
  drifts, and `surfGlow` lets the foam shine by itself. Everything goes by whole voxels, so it moves as the rest of the world is built.
- `Settings::clouds` and `Settings::stars` are in the sky for whatever mirrors it, and light nothing. Clouds shade the ground and the fog as they drift.
- `Settings::showSky` shows that sky, with its clouds, stars and sun, wherever nothing is seen, instead of the plain `background`. Its pass is
  only made once it is asked for.
- `Settings::deepClouds` puts clouds with real depth into that sky, and into what mirrors it: the same shapes and light as the large voxel renderer's
  clouds, for fair weather, marched at every pixel. They are for pictures and films, not for play. Their pipelines and noise are only made once
  they are asked for, and nothing else costs more for them.
- `Settings::gather` is for a picture of something that stands still: the mean of every frame drawn, each from another point in its pixels, in place of
  the usual anti-aliasing. Some hundreds of them are as good as drawing it as many times larger. Like the two above, it is made only once asked for.
- `Settings::wetness` darkens level ground and fills its hollows with puddles, with drops falling in them.

### Tilt-shift
`Settings::tiltShift` keeps a band across the picture sharp and softens what is above and below it, so that a world seen from above
looks like a model of one. By its `depth` it goes by where things stand, so that something tall in the band is sharp all the way up. It is
off while its `blur` is 0.

### Depth of field
`Settings::depthOfField` is a lens: what is at its `focus` is sharp, and the rest softer the further it is from there and the wider the lens.
With `gather` each frame is drawn from another point of the lens, which gives what a camera would, edges and all; bright things become discs, and
a wide lens wants more frames. Without, it is made up from one picture and its distances, for seeing it move. `Renderer::measure` asks how
far away something in the picture is, to focus there. None of it is made before it is asked for.

### Shocks
`Renderer::shocks()` bends the picture along the edge of a growing ball and sends a ripple over water and puddles. Fill it
again every frame, growing the radius and fading the strength. It is done after temporal anti-aliasing, so nothing is left
behind, and needs it to be on. It costs nothing while there are none.

### Spending less
- `Settings::renderScale` draws the picture smaller than the target and scales it up as it is tone mapped. It saves on whatever goes by the
  pixel, and on faces too once they are smaller than one. What is drawn over the scene stays sharp. Up to 2 it does the opposite, for
  pictures with finer edges.
- `Settings::lightInterval` lights and filters each face once in so many frames. These are most of the cost of a frame, and a face just come
  into view does not wait. Light then trails what moves by a few frames more.
- `Settings::settledInterval` lets faces of the volume wait so many times longer once their light has settled: nothing sudden in the lights near by, and no
  shadow's edge on them. Whatever is changing is lit as often as ever.
- `Settings::lightRays` is how many lights each face looks for, and `bounceDistance` how far a bounce goes.
- `Settings::fogSteps` is how finely fog is followed along each ray. 0 leaves it out.

### Things to know
- `note_edit` makes light settle quickly round a change to the volume. Without it, bounced light takes about a second.
- `cutCentre` / `cutRadius` leave out of the picture what stands between a point and the camera. It still casts shadows.
- `openings` do the same for up to four boxes, wherever they are seen from, such as the roof of a house somebody is in.
- `heightMask` does it by height, for up to 32 by 32 square cells. With `smooth`, the height slopes from the middle of one cell to
  the next, for a hole with rounded sides, and what it lays bare is shown as a section: its own colours in layers, lit by
  `sectionLight` and darker towards `sectionLow`. `HeightMask::cuts` says whether a point has been cut away.
- A volume may be up to 1024 voxels high.
- The view may move and zoom freely. If it turns, set `Settings::viewTurns`, or call `reset_history` at every turn. `View::up` leans it.
- A view that looks along the ground or up wants `View::middle`, as parts only block and bounce light within some way of it.
- The face table must hold the faces in view with room to spare: a few hundred thousand at 1440p. Past that, faces are
  drawn with plain ambient light (`DebugView::MissingFaces` shows them).
- It needs 14 storage buffers a shader stage, more than WebGPU's default of 8, so it does not run in every browser.

## Interfaces built from voxels (`interface_voxels.h`)

`InterfaceVoxels` draws panels, buttons, bars, cubes that fill up, models, maps and lines made of voxels, in among an
interface's shapes and text. Models share room for four million voxels; `remove_model` gives one's back. Each `Piece` is a rectangle whose pixels trace its own voxels, with shade where they meet,
shadows, and a lamp that can follow the pointer. It needs no volume and no `Renderer`.

```cpp
m_voxels.init(window.device(), window.queue());
window.get_interface_event_handler().subscribe([this](const ax::WindowInterfaceEvent& event)
	{ m_voxels.draw(event.pass, { event.format, event.sampleCount }, event.low, event.high); });
// Every frame, before it is drawn:
m_voxels.begin({ .viewport = size, .lamp = pointer, .seconds = time });
m_voxels.add({ .rect = { x, y, w, h }, .core = face, .rim = edge, .a = { 2, 3, 0, 0 }, .z = z, .cell = 4, .kind = Kind::Plate });
```

- Pieces stack with shapes, sprites and text by z. They write depth, and are drawn before the shapes of the same stretch, so
  what lies lower is hidden whichever of them it is. `Window::split_interface_at` still works: the event fires once a layer.
- Colours are given as they should look, and are lit from there: a bright one that is not lit is not as bright.
- What stands up is drawn higher up the screen by `Look::lift` of a cell for each cell of height, and shows the side below it.
- A `Plate` is worked out from a few numbers, so its size costs nothing but its pixels. Whole pixels to a cell look best.
- `Model` takes 4 samples a pixel, as it may be turned; plates and maps lie along their cells and take one.

### Not done yet
Transparent materials, automatic exposure, and light reuse between neighbouring faces (ReSTIR).

## Tests

- `test_microvoxel.cpp`: random edits against a plain map, storage, hashes, carving and hardness, dirty lists.
- `test_interface_voxels.cpp` (needs a D3D12 device): each kind of piece, stacking by z in one stretch and several, clipping.
- `test_microvoxel_renderer.cpp` (needs a D3D12 device): shadows from the volume and from parts, edits, buffer growth,
  turned and hidden parts, lights and walls, light off what is out of the picture, shocks, rain and ripples, cutting away, leaning and turning views, the sky, deep clouds, and every effect and debug view without GPU errors.
