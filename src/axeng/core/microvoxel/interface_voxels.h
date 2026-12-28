#pragma once

#include "axeng/debug/gpu_memory.h"

#include <glm/glm.hpp>
#include <webgpu/webgpu_cpp.h>

#include <cstdint>
#include <span>
#include <vector>

namespace ax::microvoxel
{
	// Parts of an interface built from voxels, drawn in with an interface's shapes and text and stacked with them by z. Each
	// piece is a rectangle whose pixels trace its own voxels, lit from one side and by a lamp that can follow the pointer.
	// See docs/microvoxel.md. Everything is on the window thread.
	class InterfaceVoxels
	{
	public:
		enum class Kind : std::uint32_t
		{
			// A slab. core: its face (alpha 0 leaves it open); rim: its edge, whose alpha is how much it glows; fill: the part of
			// it that is filled. a: rim width, rim height, face height, roughness (share of cells a step up), in cells.
			// b: share filled (below 0 for none), height of the fill, its glow, how many cells the corners are cut by.
			// turn.x: rows of studs along the top, in `extra` (alpha: how strongly).
			Plate,
			// A cube that holds cubes, seen corner on in the middle of the rectangle; `vessel_size` says how large. core: its back;
			// rim: its edges; fill: what it holds; extra: the lit part of its outline. a: share filled, height of the waves in
			// cells, glow, and the share it is still seen to have been filled to. b: share of the outline lit, cells a side; b.w:
			// brightness.
			Vessel,
			// A model, about the middle of the rectangle. core: tint; turn: a quaternion. a: from add_model. b: how much of its
			// glow shows, glow added of its own colour; b.w: brightness.
			Model,
			// A map of cells seen from above, turned an eighth. a: from set_field. b: the cell in the middle, pixels to a cell,
			// the most height. core.a: opacity. turn.x: how many cells out it has faded away, 0 for never.
			Field,
			// A line of cells. a: from x, y to x, y in pixels from the rectangle's corner. b: share lit, height, glow, thickness.
			// core and fill: unlit and lit.
			Chain,
			Shadow,	// core, fading out over a.x pixels round the rectangle
			Glow,	// the same, added
		};
		struct Piece
		{
			glm::vec4 rect{};	// pixels: x, y, width, height
			glm::vec4 clip{ 0.0f, 0.0f, -1.0f, -1.0f };	// pixels: left, top, right, bottom; none when right < left
			glm::vec4 core{ 0.1f, 0.1f, 0.1f, 1.0f }, rim{ 0.3f, 0.3f, 0.3f, 0.0f }, fill{}, extra{};	// as they should look
			glm::vec4 a{}, b{ -1.0f, 0.0f, 0.0f, 0.0f };
			glm::vec4 turn{};
			float z{}, cell{ 4.0f };	// cell: pixels
			Kind kind{};
			float seed{};
		};
		struct Look
		{
			glm::vec2 viewport{};
			glm::vec2 lamp{ -10000.0f };	// pixels
			float lampReach{ 300.0f }, lampStrength{ 1.0f };
			glm::vec3 lampColour{ 1.0f, 0.86f, 0.66f };
			glm::vec3 towardsLight{ -0.5f, -0.62f, 0.9f };	// y down, z out of the screen
			float lift{ 0.55f };	// how far up the screen a cell of height goes, of its width
			float seconds{};
		};

		bool init(const wgpu::Device&, const wgpu::Queue&);

		// Voxels x fastest, then y upwards, then z towards the viewer: red, green, blue, and what it is; 0 for none. 255 is plain
		// and takes the piece's tint, 254 is plain and keeps its own colour; 1 to 126 shines by so much and takes the tint, 127 to
		// 253 shines by so much more than 127 and does not. At most 64 a side. Models stay until removed or cleared. Returns the
		// piece's `a`; w is 0 if there is no room.
		glm::vec4 add_model(glm::ivec3 size, std::span<const std::uint32_t> voxels);
		// A map that changes: `slot` 0 to 3. Red, green, blue, then four bits of height and one that makes it shine; 0 for none.
		glm::vec4 set_field(std::uint32_t slot, glm::ivec2 size, std::span<const std::uint32_t> cells);
		// Gives back the room of one model, by what `add_model` returned. A piece already added this frame that shows it would
		// show whatever takes its place, so remove only what is not being drawn.
		void remove_model(glm::vec4 model);
		void clear_models();
		std::size_t free_words() const noexcept;

		// Starts a frame's pieces afresh.
		void begin(const Look&);
		void add(const Piece&);
		// Pixels across and down that a vessel of so many cells a side takes.
		static constexpr glm::vec2 vessel_size(float cells, float cell) noexcept { return { cells * cell * 1.4142136f, cells * cell * 1.5731322f }; }
		std::size_t count() const noexcept { return m_pieces.size(); }

		struct Target
		{
			wgpu::TextureFormat format{};
			std::uint32_t sampleCount{ 1 };
		};
		// Draws the pieces with low <= z < high into a pass with a Depth24Plus depth buffer. Before the shapes and text of the
		// same stretch, as those that lie lower are then hidden.
		void draw(wgpu::RenderPassEncoder&, const Target&, float low, float high);

		static constexpr std::size_t max_pieces{ 8192 }, model_words{ std::size_t{ 1 } << 22 }, field_words{ std::size_t{ 1 } << 15 };

	private:
		struct Pipelines
		{
			Target target{};
			wgpu::RenderPipeline solid{}, shadow{}, glow{};
		};
		const Pipelines& pipelines(const Target&);
		void upload(bool encode);

		wgpu::Device m_device{};
		wgpu::Queue m_queue{};
		std::vector<Piece> m_pieces{};
		Look m_look{};
		bool m_uploaded{};
		std::size_t m_modelEnd{};
		struct Gap { std::size_t offset{}, words{}; };
		std::vector<Gap> m_gaps{};	// below m_modelEnd, in order, none touching another
		gpu::TrackedBuffer m_viewBuffer, m_pieceBuffer, m_wordBuffer;
		wgpu::BindGroupLayout m_layout{};
		wgpu::BindGroup m_group{};
		wgpu::ShaderModule m_shader{};
		std::vector<Pipelines> m_pipelines{};
	};
}
