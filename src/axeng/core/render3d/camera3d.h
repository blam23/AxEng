#pragma once

// A perspective camera for 3D scenes. Y is up and the world is right-handed; at yaw 0 the camera looks along -Z.
// Rendering is camera-relative: the position is double precision, and everything drawn is placed relative to it in
// float, so precision holds however far from the origin the camera is. Depth is reversed with an infinite far plane
// (1 at the near plane, approaching 0 at infinity). See docs/3d.md.

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include <cmath>

namespace ax
{
	struct Camera3D
	{
		glm::dvec3 position{};
		float yaw{};	// radians about +Y; positive turns left (towards -X)
		float pitch{};	// radians; positive looks up
		float roll{};	// radians about the view direction
		float verticalFov{ 1.2217305f };	// 70 degrees
		float nearPlane{ 0.05f };
		// Sub-pixel offset in clip space units (for temporal anti-aliasing), applied to the projection.
		glm::vec2 jitter{};

		// The camera's orientation as a rotation from view space (looking along -Z) to world space.
		glm::mat3 orientation() const noexcept
		{
			const auto yawRotation{ glm::rotate(glm::mat4{ 1.0f }, yaw, glm::vec3{ 0.0f, 1.0f, 0.0f }) };
			const auto pitchRotation{ glm::rotate(glm::mat4{ 1.0f }, pitch, glm::vec3{ 1.0f, 0.0f, 0.0f }) };
			const auto rollRotation{ glm::rotate(glm::mat4{ 1.0f }, roll, glm::vec3{ 0.0f, 0.0f, 1.0f }) };
			return glm::mat3{ yawRotation * pitchRotation * rollRotation };
		}
		glm::vec3 forward() const noexcept { return orientation() * glm::vec3{ 0.0f, 0.0f, -1.0f }; }
		glm::vec3 right() const noexcept { return orientation() * glm::vec3{ 1.0f, 0.0f, 0.0f }; }
		glm::vec3 up() const noexcept { return orientation() * glm::vec3{ 0.0f, 1.0f, 0.0f }; }

		// World to view, without the translation (positions are already camera-relative).
		glm::mat4 view() const noexcept { return glm::mat4{ glm::transpose(orientation()) }; }

		// Reverse-Z, infinite far plane, WebGPU clip space (depth 0..1).
		glm::mat4 projection(float aspect) const noexcept
		{
			const float focal{ 1.0f / std::tan(verticalFov * 0.5f) };
			glm::mat4 out{ 0.0f };
			out[0][0] = focal / aspect;
			out[1][1] = focal;
			out[2][3] = -1.0f;
			out[3][2] = nearPlane;
			out[2][0] = jitter.x;
			out[2][1] = jitter.y;
			return out;
		}

		// Camera-relative view-projection.
		glm::mat4 view_projection(float aspect) const noexcept { return projection(aspect) * view(); }

		// A world position relative to the camera, in float.
		glm::vec3 relative(const glm::dvec3& world) const noexcept { return glm::vec3{ world - position }; }
	};
}
