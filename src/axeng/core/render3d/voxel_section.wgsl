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
	flags: u32,	// 1: has light, 2: no sway (scaled or rigid meshes)
};
