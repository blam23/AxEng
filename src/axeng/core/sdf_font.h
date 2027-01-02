#pragma once

#include <cstdint>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "axeng/core/error.h"
#include "axeng/core/font_sheet.h"

namespace ax
{
	// Glyphs are rasterised as signed distance fields at this pixel height. Metrics are reported at
	// sdf_font_reference_height so layouts match the bitmap font sheet.
	inline constexpr float sdf_font_pixel_height{ 48.0f };
	inline constexpr float sdf_font_reference_height{ 18.0f };
	// Distance in texels covered by the field on each side of a glyph edge.
	inline constexpr int sdf_font_spread{ 8 };
	inline constexpr uint32_t sdf_font_atlas_width{ 1024 };
	inline constexpr std::string_view sdf_font_texture_name{ "__builtin_sdf_font" };

	struct SdfGlyph
	{
		// Texel rectangle in the atlas.
		uint16_t x{};
		uint16_t y{};
		uint16_t width{};
		uint16_t height{};
		// Offset of the rectangle's top-left from the pen position on the baseline, in reference pixels.
		float xOffset{};
		float yOffset{};
		float advance{};
	};

	struct SdfFontOptions
	{
		// Codepoints to bake; empty defaults to printable ASCII (32..126).
		std::span<const uint32_t> codepoints{};
		// Fallback fonts tried in order when the primary font lacks a glyph for a codepoint.
		std::span<const std::span<const uint8_t>> fallbacks{};
		uint32_t atlasWidth{ sdf_font_atlas_width };
	};

	struct SdfFont
	{
		std::unordered_map<uint32_t, SdfGlyph> glyphs{};
		// SDF uses alpha for distance; MSDF uses encoded RGB distances with opaque alpha.
		std::vector<uint8_t> pixels{};
		uint32_t width{};
		uint32_t height{};
		float baseline{};
		float lineHeight{};
		// Reference pixels per atlas texel; scale glyph sprites by this.
		float texelScale{};
		int spread{ sdf_font_spread };

		const SdfGlyph* find_glyph(uint32_t codepoint) const noexcept
		{
			const auto it{ glyphs.find(codepoint) };
			return it == glyphs.end() ? nullptr : &it->second;
		}
	};

	std::vector<uint32_t> default_ascii_codepoints();

	Error generate_sdf_font(std::span<const uint8_t> fontData, SdfFont& font,
		float pixelHeight = sdf_font_pixel_height, int spread = sdf_font_spread, float thickness = 0.0f,
		const SdfFontOptions& options = {});
}
