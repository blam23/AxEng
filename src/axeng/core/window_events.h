#pragma once

#include <webgpu/webgpu_cpp.h>
#include <cstdint>
#include "axeng/core/forward.h"

namespace ax
{
	struct WindowUpdateEvent
	{
		double delta;
	};

	struct WindowRequestCloseEvent
	{
		Window* window;
	};

	// Before the render pass is setup
	struct WindowPreRenderEvent
	{
		double delta;
	};

	// After the render pass is setup
	struct WindowRenderEvent
	{
		double delta;
		wgpu::RenderPassEncoder& pass;
	};

	// A draw into one of the lighting passes' offscreen targets (see docs/lighting.md, "Drawing into the lighting
	// passes"). The view maps world pixels to the target: viewport size, camera position and zoom.
	struct WindowLightingDrawEvent
	{
		wgpu::RenderPassEncoder& pass;
		float viewportX, viewportY;
		float cameraX, cameraY;
		float zoom;
		// Ambient occlusion only: 0 draws into the shadow casters (offset along the shadows), 1 into the silhouettes that
		// mark where casters stand.
		std::uint32_t slot;
	};

	// Before the scene pass, with the frame's command encoder: a renderer with its own targets (a 3D scene) encodes its
	// passes and composites the result into `target`. While anything is subscribed, the scene pass keeps that colour
	// (loads rather than clears) and the 2D world and interface draw over it.
	struct WindowSceneUnderlayEvent
	{
		double delta;
		wgpu::CommandEncoder& encoder;
		// The frame's colour target: `format`, `sampleCount` samples, `width` x `height`.
		wgpu::TextureView target;
		wgpu::TextureFormat format;
		std::uint32_t sampleCount;
		std::uint32_t width, height;
		// Window::frame_pass_timing gives timestamp writes for these passes.
		Window& window;
	};

	// Before the shapes and text of a stretch of the interface's z, with a pass whose depth buffer they share: once a frame
	// for all of it, or once for each layer where Window::split_interface_at or a backdrop divides it.
	struct WindowInterfaceEvent
	{
		wgpu::RenderPassEncoder& pass;
		float low, high;	// low <= z < high
		wgpu::TextureFormat format;
		std::uint32_t sampleCount;
		std::uint32_t width, height;
	};

	struct WindowUIEvent
	{
		double delta;
	};

	struct WindowResizeEvent
	{
		uint32_t width;
		uint32_t height;
	};
}