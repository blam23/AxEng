#include "axeng/core/sdf_font.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_set>

#include <stb_truetype.h>

std::vector<uint32_t> ax::default_ascii_codepoints()
{
	std::vector<uint32_t> result{};
	result.reserve(font_glyph_count);
	for (uint32_t i{}; i < font_glyph_count; ++i)
		result.push_back(font_first_codepoint + i);
	return result;
}

ax::Error ax::generate_sdf_font(std::span<const uint8_t> fontData, SdfFont& font,
	float pixelHeight, int spread, float thickness, const SdfFontOptions& options)
{
	font = {};
	if (fontData.empty() || !std::isfinite(pixelHeight) || pixelHeight <= 0.0f || spread <= 0 ||
		!std::isfinite(thickness) || thickness < 0.0f ||
		thickness > spread * sdf_font_reference_height / pixelHeight ||
		options.atlasWidth == 0)
		return Error::InvalidTexture;

	struct LoadedFace
	{
		std::vector<unsigned char> buffer{};
		stbtt_fontinfo info{};
		float scale{};
		float referenceScale{};
	};

	std::vector<LoadedFace> faces{};
	faces.reserve(1 + options.fallbacks.size());
	const auto addFace = [&](std::span<const uint8_t> data) -> bool
	{
		if (data.empty())
			return false;
		LoadedFace face{};
		face.buffer.assign(data.begin(), data.end());
		if (stbtt_InitFont(&face.info, face.buffer.data(), 0) == 0)
			return false;
		face.scale = stbtt_ScaleForPixelHeight(&face.info, pixelHeight);
		face.referenceScale = stbtt_ScaleForPixelHeight(&face.info, sdf_font_reference_height);
		faces.push_back(std::move(face));
		return true;
	};

	if (!addFace(fontData))
		return Error::InvalidTexture;
	for (const auto& fallbackData : options.fallbacks)
	{
		if (!addFace(fallbackData))
			return Error::InvalidTexture;
	}

	const auto& primary{ faces.front() };
	font.texelScale = sdf_font_reference_height / pixelHeight;
	font.spread = spread;
	int ascent{}, descent{}, lineGap{};
	stbtt_GetFontVMetrics(&primary.info, &ascent, &descent, &lineGap);
	font.baseline = ascent * primary.referenceScale;
	font.lineHeight = std::max(sdf_font_reference_height, (ascent - descent + lineGap) * primary.referenceScale);

	std::vector<uint32_t> uniqueCodepoints{};
	if (options.codepoints.empty())
	{
		uniqueCodepoints = default_ascii_codepoints();
	}
	else
	{
		std::unordered_set<uint32_t> seen{};
		uniqueCodepoints.reserve(options.codepoints.size());
		for (const uint32_t cp : options.codepoints)
		{
			if (seen.insert(cp).second)
				uniqueCodepoints.push_back(cp);
		}
	}

	struct Raster
	{
		uint32_t codepoint{};
		int width{};
		int height{};
		std::vector<uint8_t> distance{};
	};
	std::vector<Raster> rasters{};
	rasters.reserve(uniqueCodepoints.size());
	constexpr unsigned char onEdge{ 128 };
	const float distanceScale{ static_cast<float>(onEdge) / spread };
	for (const uint32_t codepoint : uniqueCodepoints)
	{
		const auto cpInt{ static_cast<int>(codepoint) };
		const LoadedFace* chosen{};
		int glyphIndex{};
		for (const auto& face : faces)
		{
			glyphIndex = stbtt_FindGlyphIndex(&face.info, cpInt);
			if (glyphIndex != 0)
			{
				chosen = &face;
				break;
			}
		}
		if (chosen == nullptr)
		{
			if (codepoint != 32u)
				continue;
			chosen = &primary;
		}

		int advanceWidth{}, leftSideBearing{};
		stbtt_GetCodepointHMetrics(&chosen->info, cpInt, &advanceWidth, &leftSideBearing);
		auto& glyph{ font.glyphs[codepoint] };
		glyph.advance = advanceWidth * chosen->referenceScale;

		int width{}, height{}, xOffset{}, yOffset{};
		unsigned char* sdf{ stbtt_GetCodepointSDF(&chosen->info, chosen->scale, cpInt, spread, onEdge, distanceScale,
			&width, &height, &xOffset, &yOffset) };
		if (sdf == nullptr || width <= 0 || height <= 0)
		{
			if (sdf != nullptr)
				stbtt_FreeSDF(sdf, nullptr);
			continue;
		}
		glyph.xOffset = xOffset * font.texelScale;
		glyph.yOffset = yOffset * font.texelScale;
		rasters.push_back({ codepoint, width, height,
			std::vector<uint8_t>{ sdf, sdf + static_cast<size_t>(width) * static_cast<size_t>(height) } });
		stbtt_FreeSDF(sdf, nullptr);
	}

	std::stable_sort(rasters.begin(), rasters.end(), [](const Raster& lhs, const Raster& rhs)
	{
		return lhs.height > rhs.height;
	});

	// Shelf packing; the field is zero (far outside) in the gaps, so neighbours never bleed.
	constexpr uint32_t padding{ 2 };
	uint32_t cursorX{ padding };
	uint32_t cursorY{ padding };
	uint32_t rowHeight{};
	for (const auto& raster : rasters)
	{
		const auto width{ static_cast<uint32_t>(raster.width) };
		const auto height{ static_cast<uint32_t>(raster.height) };
		if (width + padding * 2 > options.atlasWidth)
			return Error::InvalidTexture;
		if (cursorX + width + padding > options.atlasWidth)
		{
			cursorX = padding;
			cursorY += rowHeight + padding;
			rowHeight = 0;
		}
		if (cursorY + height + padding > std::numeric_limits<uint16_t>::max())
			return Error::InvalidTexture;
		auto& glyph{ font.glyphs[raster.codepoint] };
		glyph.x = static_cast<uint16_t>(cursorX);
		glyph.y = static_cast<uint16_t>(cursorY);
		glyph.width = static_cast<uint16_t>(width);
		glyph.height = static_cast<uint16_t>(height);
		cursorX += width + padding;
		rowHeight = std::max(rowHeight, height);
	}
	font.width = options.atlasWidth;
	font.height = std::max<uint32_t>(4u, (cursorY + rowHeight + padding + 3) & ~3u);

	font.pixels.assign(static_cast<size_t>(font.width) * font.height * 4, 0);
	for (size_t i{}; i < font.pixels.size(); i += 4)
	{
		font.pixels[i] = 255;
		font.pixels[i + 1] = 255;
		font.pixels[i + 2] = 255;
	}
	const float thicknessOffset{ thickness / font.texelScale * distanceScale };
	for (const auto& raster : rasters)
	{
		const auto& glyph{ font.glyphs[raster.codepoint] };
		for (int y{}; y < raster.height; ++y)
		{
			for (int x{}; x < raster.width; ++x)
			{
				const size_t offset{ ((static_cast<size_t>(glyph.y) + y) * font.width + glyph.x + x) * 4 + 3 };
				const auto sample{ raster.distance[static_cast<size_t>(y) * raster.width + x] };
				font.pixels[offset] = static_cast<uint8_t>(std::clamp(
					static_cast<int>(std::lround(sample + thicknessOffset)), 0, 255));
			}
		}
	}
	return Error::Success;
}
