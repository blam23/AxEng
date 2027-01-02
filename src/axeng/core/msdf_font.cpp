#include "axeng/core/msdf_font.h"

#include "axeng/core/job_system.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <unordered_set>
#include <vector>

#include <msdfgen.h>
#include <msdfgen-ext.h>

ax::Error ax::generate_msdf_font(std::span<const uint8_t> fontData, SdfFont& font,
	const MsdfFontSettings& settings)
{
	font = {};
	if (fontData.empty() || fontData.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
		!std::isfinite(settings.pixelHeight) || settings.pixelHeight <= 0.0f || settings.spread <= 0 ||
		!std::isfinite(settings.thickness) || settings.thickness < 0.0f ||
		settings.thickness > settings.spread * sdf_font_reference_height / settings.pixelHeight ||
		(settings.errorCorrection != MsdfErrorCorrection::Disabled && settings.errorCorrection != MsdfErrorCorrection::EdgePriority && settings.errorCorrection != MsdfErrorCorrection::EdgeOnly) ||
		!std::isfinite(settings.edgeAngleThreshold) || settings.edgeAngleThreshold < 0.0 ||
		settings.atlasWidth == 0)
		return Error::InvalidTexture;

	using FreetypeHandle = std::unique_ptr<msdfgen::FreetypeHandle,
		decltype(&msdfgen::deinitializeFreetype)>;
	using FontHandle = std::unique_ptr<msdfgen::FontHandle, decltype(&msdfgen::destroyFont)>;
	FreetypeHandle freetype{ msdfgen::initializeFreetype(), &msdfgen::deinitializeFreetype };
	if (!freetype)
		return Error::GenericFailure;

	struct LoadedFace
	{
		FontHandle handle{ nullptr, &msdfgen::destroyFont };
		msdfgen::FontMetrics metrics{};
		double pixelScale{};
		double referenceScale{};
		double distanceRange{};
		double encodedThickness{};
	};

	std::vector<LoadedFace> faces{};
	faces.reserve(1 + settings.fallbacks.size());
	const auto addFace = [&](std::span<const uint8_t> data) -> Error
	{
		if (data.empty() || data.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
			return Error::InvalidTexture;
		LoadedFace face{};
		face.handle = FontHandle{ msdfgen::loadFontData(freetype.get(),
			reinterpret_cast<const msdfgen::byte*>(data.data()), static_cast<int>(data.size())),
			&msdfgen::destroyFont };
		if (!face.handle)
			return Error::InvalidTexture;
		if (!msdfgen::getFontMetrics(face.metrics, face.handle.get(), msdfgen::FONT_SCALING_EM_NORMALIZED))
			return Error::GenericFailure;
		const double metricHeight{ face.metrics.ascenderY - face.metrics.descenderY };
		if (!std::isfinite(metricHeight) || metricHeight <= 0.0)
			return Error::InvalidTexture;
		face.pixelScale = settings.pixelHeight / metricHeight;
		face.referenceScale = sdf_font_reference_height / metricHeight;
		face.distanceRange = 2.0 * settings.spread / face.pixelScale;
		face.encodedThickness = settings.thickness / face.referenceScale / face.distanceRange;
		faces.push_back(std::move(face));
		return Error::Success;
	};

	if (const auto err{ addFace(fontData) }; err != Error::Success)
		return err;
	for (const auto& fallbackData : settings.fallbacks)
	{
		if (const auto err{ addFace(fallbackData) }; err != Error::Success)
			return err;
	}

	const auto& primary{ faces.front() };
	font.texelScale = sdf_font_reference_height / settings.pixelHeight;
	font.spread = settings.spread;
	font.baseline = static_cast<float>(primary.metrics.ascenderY * primary.referenceScale);
	font.lineHeight = static_cast<float>(std::max<double>(sdf_font_reference_height,
		primary.metrics.lineHeight * primary.referenceScale));

	std::vector<uint32_t> uniqueCodepoints{};
	if (settings.codepoints.empty())
	{
		uniqueCodepoints = default_ascii_codepoints();
	}
	else
	{
		std::unordered_set<uint32_t> seen{};
		uniqueCodepoints.reserve(settings.codepoints.size());
		for (const uint32_t cp : settings.codepoints)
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
		std::vector<std::uint8_t> rgba{};
		int left{}, top{};
		double pixelScale{};
		double distanceRange{};
		double encodedThickness{};
		msdfgen::Shape shape{};
	};
	std::vector<Raster> rasters{};
	rasters.reserve(uniqueCodepoints.size());
	for (const uint32_t codepoint : uniqueCodepoints)
	{
		const auto unicode{ static_cast<msdfgen::unicode_t>(codepoint) };
		const LoadedFace* chosen{};
		msdfgen::GlyphIndex glyphIndex{};
		for (const auto& face : faces)
		{
			if (msdfgen::getGlyphIndex(glyphIndex, face.handle.get(), unicode) && glyphIndex.getIndex() != 0)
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

		msdfgen::Shape shape{};
		double advance{};
		const bool loaded{ glyphIndex.getIndex() != 0
			? msdfgen::loadGlyph(shape, chosen->handle.get(), glyphIndex, msdfgen::FONT_SCALING_EM_NORMALIZED, &advance)
			: msdfgen::loadGlyph(shape, chosen->handle.get(), unicode, msdfgen::FONT_SCALING_EM_NORMALIZED, &advance) };
		if (!loaded)
			return Error::GenericFailure;
		auto& glyph{ font.glyphs[codepoint] };
		glyph.advance = static_cast<float>(advance * chosen->referenceScale);
		if (shape.edgeCount() == 0)
			continue;

		shape.normalize();
		if (!shape.validate())
			return Error::GenericFailure;
		shape.orientContours();
		switch (settings.edgeColoring)
		{
		case MsdfEdgeColoring::Simple:
			msdfgen::edgeColoringSimple(shape, settings.edgeAngleThreshold);
			break;
		case MsdfEdgeColoring::ByDistance:
			msdfgen::edgeColoringByDistance(shape, settings.edgeAngleThreshold);
			break;
		default:
			return Error::InvalidTexture;
		}
		const auto bounds{ shape.getBounds() };
		const int left{ static_cast<int>(std::floor(bounds.l * chosen->pixelScale)) - settings.spread };
		const int right{ static_cast<int>(std::ceil(bounds.r * chosen->pixelScale)) + settings.spread };
		const int bottom{ static_cast<int>(std::floor(bounds.b * chosen->pixelScale)) - settings.spread };
		const int top{ static_cast<int>(std::ceil(bounds.t * chosen->pixelScale)) + settings.spread };
		const int glyphWidth{ right - left };
		const int glyphHeight{ top - bottom };
		if (glyphWidth <= 0 || glyphHeight <= 0 ||
			glyphWidth > std::numeric_limits<std::uint16_t>::max() ||
			glyphHeight > std::numeric_limits<std::uint16_t>::max())
			return Error::InvalidTexture;

		glyph.xOffset = static_cast<float>(left * font.texelScale);
		glyph.yOffset = static_cast<float>(-top * font.texelScale);
		rasters.push_back({
			.codepoint = codepoint,
			.width = glyphWidth,
			.height = glyphHeight,
			.left = left,
			.top = top,
			.pixelScale = chosen->pixelScale,
			.distanceRange = chosen->distanceRange,
			.encodedThickness = chosen->encodedThickness,
			.shape = std::move(shape)
		});
	}

	// The slow part, and every glyph's is its own.
	const auto fill{ [&](Raster& raster)
	{
		const auto& shape{ raster.shape };
		const int glyphWidth{ raster.width }, glyphHeight{ raster.height }, left{ raster.left }, top{ raster.top };
		msdfgen::Bitmap<float, 3> bitmap{ glyphWidth, glyphHeight, msdfgen::Y_DOWNWARD };
		const msdfgen::Projection projection{
			msdfgen::Vector2(raster.pixelScale, -raster.pixelScale),
			msdfgen::Vector2(-left / raster.pixelScale, -top / raster.pixelScale) };
		const msdfgen::SDFTransformation transformation{ projection, msdfgen::Range(raster.distanceRange) };
		msdfgen::MSDFGeneratorConfig generatorConfig{};
		switch (settings.errorCorrection)
		{
		case MsdfErrorCorrection::Disabled:
			generatorConfig.errorCorrection.mode = msdfgen::ErrorCorrectionConfig::DISABLED;
			break;
		case MsdfErrorCorrection::EdgePriority:
			generatorConfig.errorCorrection.mode = msdfgen::ErrorCorrectionConfig::EDGE_PRIORITY;
			break;
		case MsdfErrorCorrection::EdgeOnly:
			generatorConfig.errorCorrection.mode = msdfgen::ErrorCorrectionConfig::EDGE_ONLY;
			break;
		default: break; // turned down above
		}
		msdfgen::generateMSDF(bitmap, shape, transformation, generatorConfig);

		raster.rgba.resize(static_cast<std::size_t>(glyphWidth) * glyphHeight * 4);
		for (int y{}; y < glyphHeight; ++y)
		{
			for (int x{}; x < glyphWidth; ++x)
			{
				const auto* channels{ bitmap(x, glyphHeight - y - 1) };
				const auto offset{ (static_cast<std::size_t>(y) * glyphWidth + x) * 4 };
				for (std::size_t channel{}; channel < 3; ++channel)
				{
					const auto value{ std::clamp(
						static_cast<int>(std::lround((channels[channel] + raster.encodedThickness) * 255.0)),
						0, 255) };
					raster.rgba[offset + channel] = static_cast<std::uint8_t>(value);
				}
				raster.rgba[offset + 3] = 255;
			}
		}
	} };
	JobSystem jobs{};
	jobs.parallel_for(rasters.size(), 1, [&](std::size_t begin, std::size_t end) { for (auto i{ begin }; i < end; ++i) fill(rasters[i]); });

	std::stable_sort(rasters.begin(), rasters.end(), [](const Raster& lhs, const Raster& rhs)
	{
		return lhs.height > rhs.height;
	});
	constexpr std::uint32_t padding{ 2 };
	std::uint32_t cursorX{ padding };
	std::uint32_t cursorY{ padding };
	std::uint32_t rowHeight{};
	for (const auto& raster : rasters)
	{
		const auto glyphWidth{ static_cast<std::uint32_t>(raster.width) };
		const auto glyphHeight{ static_cast<std::uint32_t>(raster.height) };
		if (glyphWidth + padding * 2 > settings.atlasWidth)
			return Error::InvalidTexture;
		if (cursorX + glyphWidth + padding > settings.atlasWidth)
		{
			cursorX = padding;
			cursorY += rowHeight + padding;
			rowHeight = 0;
		}
		if (cursorY + glyphHeight + padding > std::numeric_limits<std::uint16_t>::max())
			return Error::InvalidTexture;
		auto& glyph{ font.glyphs[raster.codepoint] };
		glyph.x = static_cast<std::uint16_t>(cursorX);
		glyph.y = static_cast<std::uint16_t>(cursorY);
		glyph.width = static_cast<std::uint16_t>(glyphWidth);
		glyph.height = static_cast<std::uint16_t>(glyphHeight);
		cursorX += glyphWidth + padding;
		rowHeight = std::max(rowHeight, glyphHeight);
	}
	font.width = settings.atlasWidth;
	font.height = std::max<std::uint32_t>(4u, (cursorY + rowHeight + padding + 3) & ~3u);
	font.pixels.assign(static_cast<std::size_t>(font.width) * font.height * 4, 0);
	for (const auto& raster : rasters)
	{
		const auto& glyph{ font.glyphs[raster.codepoint] };
		for (std::uint32_t y{}; y < glyph.height; ++y)
		{
			const auto sourceOffset{ static_cast<std::size_t>(y) * glyph.width * 4 };
			const auto targetOffset{
				(static_cast<std::size_t>(glyph.y + y) * font.width + glyph.x) * 4 };
			std::memcpy(font.pixels.data() + targetOffset, raster.rgba.data() + sourceOffset,
				static_cast<std::size_t>(glyph.width) * 4);
		}
	}
	return Error::Success;
}
