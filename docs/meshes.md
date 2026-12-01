# Meshes

`MeshRenderer` (`src/axeng/core/meshes/`) draws triangle meshes in the 2D world: top down, with the same view as
sprites and shapes (x right and y down in world pixels) and z as height towards the viewer. Each mesh is made of
rigid **parts** that every draw can move on its own, so things that fold, hinge or open (flat-folded sheets, lids,
doors) are one mesh on the GPU and a handful of matrices a frame.

## Building a mesh

```cpp
ax::MeshData data;
// A flat convex polygon: one part, a front and a back colour, outlined along its own edges.
data.add_polygon(points, /*part*/ 0, ax::pack_mesh_colour(front), ax::pack_mesh_colour(back));
std::shared_ptr<const ax::Mesh> mesh{ ax::MeshRenderer::create_mesh(data) }; // window thread
```

- `add_polygon` fans the polygon into triangles with vertices of their own. Its front faces along
  `(p1 - p0) x (p2 - p0)`: with y down, points running clockwise on the screen face the viewer.
- Vertices (`MeshVertex`) can be written by hand too: position, the front's normal, front and back colours, and a packed
  part, triangle corner and outlined-edge mask. Outlines need each triangle to have its own three vertices.
- Meshes are kept on the GPU until the last `shared_ptr` goes. Up to 65536 parts.

## Drawing

```cpp
std::array<glm::mat4, 2> parts{ glm::mat4{ 1.0f }, ax::mesh_hinge(creaseStart, creaseEnd, angle) };
ax::MeshDraw draw{ .mesh = mesh, .transform = sheetToWorld, .parts = parts, .z = 3.0f };
ax::MeshRenderer::draw(event.pass, std::span{ &draw, 1 });
```

Draw in the window's render event (the lit scene pass). `Window` initialises the renderer and sets its view each frame.

- `transform` places the mesh; `parts[i]` moves part i first (a vertex whose part is past the end takes the last one;
  no parts leaves every part where it is). Parts must be rigid: rotations, reflections, translations, uniform scale.
- `mesh_hinge(a, b, radians)` turns about the line through `a` and `b`, right-handed about `a -> b`. A fold animation is
  a hinge per moving part, its angle eased over the fold; parts carried by an earlier fold multiply that fold's
  hinge into their own.
- Each side is drawn in its own colour, times `tint`: where a triangle's transformed normal points away from the viewer,
  its back is seen. Nothing is culled.
- **Depth.** `z` orders the draw against sprites and shapes as their z does (reverse Z, higher is in front). Each
  point's height adds `height * MeshShading::heightScale` to it (1/1024 by default), so within a mesh higher points
  are in front, and stacked layers a fraction of a pixel apart stay apart. Keep heights times the scale small against
  the z gaps between things that should not cut into each other.
- **Outlines** blend `outline.rgb` by `outline.a` over `outlineWidth` screen pixels inside each outlined edge (every
  polygon edge from `add_polygon`), so layers of one colour stacked flat still read apart.
- **Shading.** `MeshRenderer::set_shading` (from the next frame) sets a light direction and strength. A face turned to
  the viewer keeps its own colour; a tilted one is scaled by Lambert's law against that (at most 1.5 times). The light
  map then lights meshes like any other lit content.
- Consecutive draws of the same mesh go in one instanced draw call. Opaque only.

## Surface lighting

With `LightingSettings::surfaces`, subscribe to `Window::get_surface_draw_event_handler()` and call
`MeshRenderer::draw_surfaces(event.pass, draws)` with the same draws: it writes the seen side's normal and `roughness`
into the surface targets, so the lighting shades meshes by the lights around them. Set `MeshShading::strength` to 0
then, so they are not shaded twice.

## Tests

`src/tests/core/test_mesh_renderer.cpp` (GPU tests skip without a D3D12 device).
