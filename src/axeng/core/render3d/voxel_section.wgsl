// A voxel section (one draw): struct SectionGpu in voxel_renderer.cpp. Shared by voxel_render.wgsl and voxel_cull.wgsl.

struct Section
{
	model: mat4x4f,	// voxel coordinates to camera-relative world
	previousModel: mat4x4f,	// last frame's, relative to last frame's camera (for motion vectors)
	boundsMin: vec4f,	// local bounds (GPU culling)
	boundsMax: vec4f,
	quadOffset: u32,
	opaque: u32,	// quad counts
	translucent: u32,
	// 1: has light, 2: no sway (scaled or rigid meshes), 4: moving (its shadow is drawn every frame); bits 8..11: the texture
	// shift (a texture spans 2^shift voxels, for fine meshes: VoxelRenderer::draw_fine). 16: drawn rigidly at unit scale, with
	// its own occupancy (voxel::VoxelOccupancy) after its quads, for relief in its own space.
	flags: u32,
	// Where each group of opaque quads starts, from the section's first quad: the six faces (+X, -X, +Y, -Y, +Z, -Z), then
	// the crossed plants; [7] is the opaque count. Culling skips the faces looking away from the view or the sun.
	faceStart: array<u32, 8>,
	// Dithered crossfade for scaled meshes (VoxelRenderer::DrawFade): camera-relative rectangles {min x, max x, min z, max z};
	// the bands are boundsMin.w (fadeOut) and boundsMax.w (fadeIn), zero when off.
	fadeOut: vec4f,
	fadeIn: vec4f,
};
