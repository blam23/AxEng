#include "axeng/core/lua/bindings/lua_shape_bindings.h"

#include "axeng/core/shapes/debug_shapes.h"
#include "axeng/core/shapes/shape_renderer.h"

#include <algorithm>
#include <format>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <variant>

namespace
{
	using namespace std::string_view_literals;

	constexpr const char* key_paint{ "paint" };

	bool is_nil_type(sol::type type)
	{
		return type == sol::type::lua_nil || type == sol::type::none;
	}

	std::optional<float> component(const sol::table& t, const char* name, int index)
	{
		auto o{ t.get<sol::object>(name) };
		if (!o.valid() || is_nil_type(o.get_type()))
			o = t.get<sol::object>(index);
		if (o.get_type() != sol::type::number)
			return std::nullopt;
		return o.as<float>();
	}

	// { r = .., g = .., b = .., a = .. } or { r, g, b, a }. Alpha defaults to 1.
	std::optional<glm::vec4> colour_from_table(const sol::table& t)
	{
		const auto r{ component(t, "r", 1) };
		const auto g{ component(t, "g", 2) };
		const auto b{ component(t, "b", 3) };
		const auto a{ component(t, "a", 4) };
		if (r && g && b)
			return glm::vec4{ *r, *g, *b, a.value_or(1.0f) };
		return std::nullopt;
	}

	class ShapeParser
	{
	public:
		ShapeParser(sol::table table, std::string_view type)
			: m_table(std::move(table)), m_type(type)
		{
		}

		[[noreturn]] void fail(std::string_view key, std::string_view message) const
		{
			throw sol::error(std::format("invalid {} shape: '{}' {}", m_type, key, message));
		}

		sol::object field(const char* key) const
		{
			return m_table.get<sol::object>(key);
		}

		static bool is_nil(const sol::object& o)
		{
			return !o.valid() || o.get_type() == sol::type::lua_nil || o.get_type() == sol::type::none;
		}

		std::optional<float> opt_number(const char* key) const
		{
			const auto o{ field(key) };
			if (is_nil(o))
				return std::nullopt;
			if (o.get_type() != sol::type::number)
				fail(key, "must be a number");
			return o.as<float>();
		}

		float number(const char* key) const
		{
			const auto value{ opt_number(key) };
			if (!value)
				fail(key, "is required");
			return *value;
		}

		std::optional<bool> opt_bool(const char* key) const
		{
			const auto o{ field(key) };
			if (is_nil(o))
				return std::nullopt;
			if (o.get_type() != sol::type::boolean)
				fail(key, "must be a boolean");
			return o.as<bool>();
		}

		// vec2 usertype, { x = .., y = .. } or { .., .. }. Numbers are accepted when allowScalar is set.
		glm::vec2 to_vec2(const sol::object& o, std::string_view key, bool allowScalar = false) const
		{
			if (o.is<glm::vec2>())
				return o.as<glm::vec2>();

			if (allowScalar && o.get_type() == sol::type::number)
				return glm::vec2{ o.as<float>() };

			if (o.get_type() == sol::type::table)
			{
				const auto t{ o.as<sol::table>() };
				const auto x{ component(t, "x", 1) };
				const auto y{ component(t, "y", 2) };
				if (x && y)
					return { *x, *y };
			}

			fail(key, allowScalar
				? "must be a number, vec2, { x, y } or { x = .., y = .. }"
				: "must be a vec2, { x, y } or { x = .., y = .. }");
		}

		glm::vec4 to_vec4(const sol::object& o, std::string_view key) const
		{
			if (o.is<glm::vec4>())
				return o.as<glm::vec4>();

			if (o.get_type() == sol::type::table)
			{
				const auto t{ o.as<sol::table>() };
				const auto x{ component(t, "x", 1) };
				const auto y{ component(t, "y", 2) };
				const auto z{ component(t, "z", 3) };
				const auto w{ component(t, "w", 4) };
				if (x && y && z && w)
					return { *x, *y, *z, *w };
			}

			fail(key, "must be a vec4 or { x, y, z, w }");
		}

		std::optional<glm::vec2> opt_vec2(const char* key, bool allowScalar = false) const
		{
			const auto o{ field(key) };
			if (is_nil(o))
				return std::nullopt;
			return to_vec2(o, key, allowScalar);
		}

		std::optional<glm::vec4> opt_vec4(const char* key) const
		{
			const auto o{ field(key) };
			if (is_nil(o))
				return std::nullopt;
			return to_vec4(o, key);
		}

		glm::vec2 vec2(const char* key) const
		{
			const auto value{ opt_vec2(key) };
			if (!value)
				fail(key, "is required");
			return *value;
		}

		// Reads `key` as a vec2, falling back to separate number fields (e.g. x/y). Returns
		// std::nullopt when neither form is present.
		std::optional<glm::vec2> opt_vec2_or(const char* key, const char* xKey, const char* yKey) const
		{
			if (auto value{ opt_vec2(key) })
				return value;

			const auto x{ opt_number(xKey) };
			const auto y{ opt_number(yKey) };
			if (x.has_value() != y.has_value())
				fail(x ? yKey : xKey, std::format("is required when '{}' is set", x ? xKey : yKey));
			if (!x)
				return std::nullopt;
			return glm::vec2{ *x, *y };
		}

		glm::vec2 vec2_or(const char* key, const char* xKey, const char* yKey) const
		{
			const auto value{ opt_vec2_or(key, xKey, yKey) };
			if (!value)
				fail(key, std::format("is required (or '{}' and '{}')", xKey, yKey));
			return *value;
		}

		// vec4 usertype, { r = .., g = .., b = .., a = .. } or { r, g, b, a }. Alpha defaults to 1.
		glm::vec4 to_colour(const sol::object& o, std::string_view key) const
		{
			if (o.is<glm::vec4>())
				return o.as<glm::vec4>();

			if (o.get_type() == sol::type::table)
			{
				if (const auto colour{ colour_from_table(o.as<sol::table>()) })
					return *colour;
			}

			fail(key, "must be a vec4, { r, g, b, a } or { r = .., g = .., b = .., a = .. }");
		}

		std::optional<glm::vec4> opt_colour(const char* key) const
		{
			const auto o{ field(key) };
			if (is_nil(o))
				return std::nullopt;
			return to_colour(o, key);
		}

		std::vector<glm::vec2> points(const char* key) const
		{
			const auto o{ field(key) };
			if (o.get_type() != sol::type::table)
				fail(key, "must be an array of points");

			const auto t{ o.as<sol::table>() };
			std::vector<glm::vec2> result;
			result.reserve(t.size());
			for (std::size_t i = 1; i <= t.size(); ++i)
				result.push_back(to_vec2(t.get<sol::object>(i), std::format("{}[{}]", key, i)));
			return result;
		}

		template <typename S>
		void common(S& shape) const
		{
			if (const auto fill{ opt_colour("fill") })
				shape.fill = *fill;

			const auto outline{ field("outline") };
			if (!is_nil(outline))
			{
				if (outline.get_type() != sol::type::table)
					fail("outline", "must be a table { colour = .., thickness = .. }");

				const ShapeParser outlineParser{ outline.as<sol::table>(), m_type };
				if (const auto colour{ outlineParser.opt_colour("colour") })
					shape.outline.colour = *colour;
				else if (const auto color{ outlineParser.opt_colour("color") })
					shape.outline.colour = *color;
				shape.outline.thickness = outlineParser.opt_number("thickness").value_or(1.0f);
			}

			if (const auto rotation{ opt_number("rotation") })
				shape.rotation = *rotation;
			if (const auto z{ opt_number("z") })
				shape.z = *z;
			if (const auto screenSpace{ opt_bool("screen_space") })
				shape.screenSpace = *screenSpace;
			if (const auto unlit{ opt_bool("unlit") })
				shape.unlit = *unlit;
			if (const auto clipRect{ opt_vec4("clip_rect") })
				shape.clipRect = *clipRect;

			const auto surface{ field("surface") };
			if (!is_nil(surface))
			{
				if (surface.get_type() != sol::type::table)
					fail("surface", "must be a table");
				shape.surface = std::make_shared<const ax::ShapeSurface>(ShapeParser{ surface.as<sol::table>(), m_type }.surface());
			}

			if constexpr (requires { shape.segments; })
			{
				if (const auto segments{ opt_number("segments") })
				{
					if (*segments < 0.0f)
						fail("segments", "must not be negative");
					shape.segments = static_cast<std::uint32_t>(*segments);
				}
			}
		}

		// A shape's surface table (ax::ShapeSurface): paint = "fill" | "linear" | "radial" | "pattern", colours (up to 4),
		// stops, from, to, radius, pattern, scale, rotation, seed, contrast, values, ramp, unit, height, bevel,
		// profile = "flat" | "pillow" | "chamfer" | "dome" | "recess" | "smooth", blend = "replace" | "add", bump, roughness, emissive.
		ax::ShapeSurface surface() const
		{
			ax::ShapeSurface result{};
			const auto choose = [this]<typename E>(const char* key, std::initializer_list<std::pair<std::string_view, E>> names, E fallback)
			{
				const auto o{ field(key) };
				if (is_nil(o))
					return fallback;
				if (o.get_type() == sol::type::string)
					for (const auto& [name, value] : names)
						if (o.as<std::string_view>() == name)
							return value;
				fail(key, "is not one of its names");
			};
			using S = ax::ShapeSurface;
			result.paint = choose(key_paint, { std::pair{ "fill"sv, S::Paint::Fill }, std::pair{ "linear"sv, S::Paint::Linear },
				std::pair{ "radial"sv, S::Paint::Radial }, std::pair{ "pattern"sv, S::Paint::Pattern } }, S::Paint::Fill);
			result.profile = choose("profile", { std::pair{ "flat"sv, S::Profile::Flat }, std::pair{ "pillow"sv, S::Profile::Pillow },
				std::pair{ "chamfer"sv, S::Profile::Chamfer }, std::pair{ "dome"sv, S::Profile::Dome },
				std::pair{ "recess"sv, S::Profile::Recess }, std::pair{ "smooth"sv, S::Profile::Smooth } }, S::Profile::Flat);
			result.blend = choose("blend", { std::pair{ "replace"sv, S::Blend::Replace }, std::pair{ "add"sv, S::Blend::Add } },
				S::Blend::Replace);

			const auto colours{ field("colours") };
			if (!is_nil(colours))
			{
				if (colours.get_type() != sol::type::table)
					fail("colours", "must be an array of colours");
				const auto list{ colours.as<sol::table>() };
				const auto count{ std::min<std::size_t>(list.size(), 4) };
				for (std::size_t i{}; i < count; ++i)
					result.colours[i] = to_colour(list.get<sol::object>(i + 1), "colours");
				result.stopCount = static_cast<std::uint32_t>(std::max<std::size_t>(count, 1));
			}
			const auto stops{ field("stops") };
			if (!is_nil(stops))
			{
				if (stops.get_type() != sol::type::table)
					fail("stops", "must be an array of numbers");
				const auto list{ stops.as<sol::table>() };
				for (std::size_t i{}; i < std::min<std::size_t>(list.size(), 4); ++i)
					result.stops[i] = list.get_or(i + 1, 0.0f);
			}
			else if (result.stopCount > 1)
				for (std::uint32_t i{}; i < result.stopCount; ++i)
					result.stops[i] = static_cast<float>(i) / static_cast<float>(result.stopCount - 1);
			if (const auto from{ opt_vec2("from") })
				result.from = *from;
			if (const auto to{ opt_vec2("to") })
				result.to = *to;
			if (const auto values{ opt_vec4("values") })
				result.values = *values;
			if (const auto ramp{ opt_vec2("ramp") })
				result.ramp = *ramp;
			const auto number = [this](const char* key, float& out)
			{
				if (const auto value{ opt_number(key) })
					out = *value;
			};
			float pattern{ static_cast<float>(result.pattern) };
			number("pattern", pattern);
			if (pattern < 0.0f)
				fail("pattern", "must not be negative");
			result.pattern = static_cast<std::uint32_t>(pattern);
			number("radius", result.radius);
			number("scale", result.scale);
			number("rotation", result.rotation);
			number("seed", result.seed);
			number("contrast", result.contrast);
			number("unit", result.unit);
			number("height", result.height);
			number("bevel", result.bevel);
			number("bump", result.bump);
			number("roughness", result.roughness);
			number("emissive", result.emissive);
			return result;
		}

		ax::LineCap cap() const
		{
			const auto o{ field("cap") };
			if (is_nil(o))
				return ax::LineCap::Butt;
			if (o.get_type() == sol::type::string)
			{
				const auto name{ o.as<std::string_view>() };
				if (name == "butt"sv)
					return ax::LineCap::Butt;
				if (name == "square"sv)
					return ax::LineCap::Square;
				if (name == "round"sv)
					return ax::LineCap::Round;
			}
			fail("cap", "must be one of \"butt\", \"square\" or \"round\"");
		}

	private:
		sol::table m_table;
		std::string_view m_type;
	};

	// Positional arguments for the pass.debug_* functions. Accepts both pass.debug_x(...) and
	// pass:debug_x(...) by skipping a leading render pass.
	class DebugArgs
	{
	public:
		DebugArgs(const sol::variadic_args& args, std::string_view function)
			: m_args(args), m_function(function)
		{
			if (m_args.size() > 0 && m_args[0].is<wgpu::RenderPassEncoder>())
				m_offset = 1;
		}

		[[noreturn]] void fail(std::size_t index, std::string_view name, std::string_view message) const
		{
			throw sol::error(std::format("{}: argument {} ('{}') {}", m_function, index + 1, name, message));
		}

		std::optional<float> opt_number(std::size_t index, std::string_view name) const
		{
			const auto arg{ at(index) };
			if (!arg)
				return std::nullopt;
			if (arg->get_type() != sol::type::number)
				fail(index, name, "must be a number");
			return arg->get<float>();
		}

		float number(std::size_t index, std::string_view name) const
		{
			const auto value{ opt_number(index, name) };
			if (!value)
				fail(index, name, "is required");
			return *value;
		}

		glm::vec2 vec2(std::size_t index, std::string_view xName, std::string_view yName) const
		{
			return { number(index, xName), number(index + 1, yName) };
		}

		glm::vec4 colour(std::size_t index) const
		{
			const auto arg{ at(index) };
			if (!arg)
				return ax::DebugShapes::default_colour;
			if (arg->is<glm::vec4>())
				return arg->get<glm::vec4>();
			if (arg->get_type() == sol::type::table)
			{
				if (const auto colour{ colour_from_table(arg->get<sol::table>()) })
					return *colour;
			}
			fail(index, "colour", "must be a vec4, { r, g, b, a } or { r = .., g = .., b = .., a = .. }");
		}

	private:
		std::optional<sol::stack_proxy> at(std::size_t index) const
		{
			const auto i{ index + m_offset };
			if (i >= m_args.size())
				return std::nullopt;
			auto arg{ m_args[static_cast<std::ptrdiff_t>(i)] };
			if (is_nil_type(arg.get_type()))
				return std::nullopt;
			return arg;
		}

		const sol::variadic_args& m_args;
		std::string_view m_function;
		std::size_t m_offset{ 0 };
	};

	void register_render_pass(sol::state& state)
	{
		using ax::DebugShapes;

		state.new_usertype<wgpu::RenderPassEncoder>
		(
			"render_pass",
			sol::no_constructor,

			// pass.debug_rect_fill(x, y, width, height, [colour])
			"debug_rect_fill",
			[](sol::variadic_args va)
			{
				const DebugArgs args{ va, "debug_rect_fill" };
				DebugShapes::rect_fill(args.vec2(0, "x", "y"), args.vec2(2, "width", "height"), args.colour(4));
			},
			// pass.debug_rect_outline(x, y, width, height, [colour], [thickness = 1])
			"debug_rect_outline",
			[](sol::variadic_args va)
			{
				const DebugArgs args{ va, "debug_rect_outline" };
				DebugShapes::rect_outline(args.vec2(0, "x", "y"), args.vec2(2, "width", "height"), args.colour(4),
					args.opt_number(5, "thickness").value_or(1.0f));
			},
			// pass.debug_circle_fill(x, y, radius, [colour])
			"debug_circle_fill",
			[](sol::variadic_args va)
			{
				const DebugArgs args{ va, "debug_circle_fill" };
				DebugShapes::circle_fill(args.vec2(0, "x", "y"), args.number(2, "radius"), args.colour(3));
			},
			// pass.debug_circle_outline(x, y, radius, [colour], [thickness = 1])
			"debug_circle_outline",
			[](sol::variadic_args va)
			{
				const DebugArgs args{ va, "debug_circle_outline" };
				DebugShapes::circle_outline(args.vec2(0, "x", "y"), args.number(2, "radius"), args.colour(3),
					args.opt_number(4, "thickness").value_or(1.0f));
			},
			// pass.debug_line(x1, y1, x2, y2, [colour], [thickness = 1])
			"debug_line",
			[](sol::variadic_args va)
			{
				const DebugArgs args{ va, "debug_line" };
				DebugShapes::line(args.vec2(0, "x1", "y1"), args.vec2(2, "x2", "y2"), args.colour(4),
					args.opt_number(5, "thickness").value_or(1.0f));
			},
			// pass.debug_point(x, y, [colour], [radius = 3])
			"debug_point",
			[](sol::variadic_args va)
			{
				const DebugArgs args{ va, "debug_point" };
				DebugShapes::circle_fill(args.vec2(0, "x", "y"), args.opt_number(3, "radius").value_or(3.0f), args.colour(2));
			}
		);
	}

	using ax::lua::bindings::LuaShapeList;

	ax::Shape& shape_at(LuaShapeList& list, std::size_t index)
	{
		if (index < 1 || index > list.shapes.size())
			throw sol::error(std::format("shape index {} is out of range (list has {} shapes)", index, list.shapes.size()));
		return list.shapes[index - 1];
	}

	glm::vec4 rgba(float r, float g, float b, sol::optional<float> a)
	{
		return { r, g, b, a.value_or(1.0f) };
	}

	sol::table stats_table(sol::this_state ts)
	{
		const auto stats{ ax::ShapeRenderer::last_draw_stats() };
		sol::state_view lua{ ts };
		auto table{ lua.create_table() };
		table["draw_calls"] = stats.drawCalls;
		table["vertices"] = stats.vertices;
		table["indices"] = stats.indices;
		return table;
	}
}

ax::Shape ax::lua::bindings::shape_from_table(const sol::table& description)
{
	const auto typeObject{ description.get<sol::object>("type") };
	if (typeObject.get_type() != sol::type::string)
		throw sol::error("invalid shape: 'type' must be one of \"circle\", \"ellipse\", \"disk\", \"rectangle\", \"triangle\", \"line\" or \"polygon\"");

	const auto type{ typeObject.as<std::string>() };
	const ShapeParser p{ description, type };

	if (type == "circle")
	{
		ax::Circle circle{};
		circle.position = p.vec2_or("position", "x", "y");
		circle.radius = p.number("radius");
		p.common(circle);
		return circle;
	}

	if (type == "ellipse")
	{
		ax::Ellipse ellipse{};
		ellipse.position = p.vec2_or("position", "x", "y");
		ellipse.radii = p.vec2_or("radii", "rx", "ry");
		p.common(ellipse);
		return ellipse;
	}

	// A ring or a slice of one: outer_radius (or radius), inner_radius (0, a solid disk), and start_angle and
	// end_angle in radians (0 and a full turn).
	if (type == "disk")
	{
		ax::Disk disk{};
		disk.position = p.vec2_or("position", "x", "y");
		if (const auto outer{ p.opt_number("outer_radius") })
			disk.outerRadius = *outer;
		else
			disk.outerRadius = p.number("radius");
		disk.innerRadius = p.opt_number("inner_radius").value_or(0.0f);
		disk.startAngle = p.opt_number("start_angle").value_or(0.0f);
		disk.endAngle = p.opt_number("end_angle").value_or(disk.startAngle + 6.28318530718f);
		p.common(disk);
		return disk;
	}

	if (type == "rectangle" || type == "rect")
	{
		ax::Rectangle rect{};
		rect.position = p.vec2_or("position", "x", "y");
		rect.size = p.vec2_or("size", "width", "height");
		rect.cornerRadius = p.opt_number("corner_radius").value_or(0.0f);
		p.common(rect);
		return rect;
	}

	if (type == "triangle")
	{
		ax::Triangle triangle{};
		triangle.position = p.opt_vec2_or("position", "x", "y").value_or(glm::vec2{ 0.0f });
		const auto points{ p.points("points") };
		if (points.size() != 3)
			p.fail("points", std::format("must contain exactly 3 points, got {}", points.size()));
		std::copy(points.begin(), points.end(), triangle.points.begin());
		triangle.scale = p.opt_vec2("scale", true).value_or(glm::vec2{ 1.0f });
		p.common(triangle);
		return triangle;
	}

	if (type == "polygon")
	{
		ax::Polygon polygon{};
		polygon.position = p.opt_vec2_or("position", "x", "y").value_or(glm::vec2{ 0.0f });
		polygon.points = p.points("points");
		polygon.scale = p.opt_vec2("scale", true).value_or(glm::vec2{ 1.0f });
		p.common(polygon);
		return polygon;
	}

	if (type == "line")
	{
		ax::Line line{};
		line.start = p.vec2_or("start", "x1", "y1");
		// "end" is a Lua keyword, so "finish" is accepted as a friendlier alternative to ["end"].
		if (const auto finish{ p.opt_vec2("finish") })
			line.end = *finish;
		else
			line.end = p.vec2_or("end", "x2", "y2");
		line.thickness = p.opt_number("thickness").value_or(1.0f);
		line.cap = p.cap();
		p.common(line);
		return line;
	}

	throw sol::error(std::format("invalid shape: unknown type \"{}\"", type));
}

void ax::lua::bindings::shapes_from_table(const sol::table& descriptions, ax::ShapeList& out)
{
	if (!ShapeParser::is_nil(descriptions.get<sol::object>("type")))
	{
		out.push_back(shape_from_table(descriptions));
		return;
	}

	const auto count{ descriptions.size() };
	out.reserve(out.size() + count);
	for (std::size_t i = 1; i <= count; ++i)
	{
		const auto entry{ descriptions.get<sol::object>(i) };
		if (entry.get_type() != sol::type::table)
			throw sol::error(std::format("invalid shape at index {}: expected a table", i));
		out.push_back(shape_from_table(entry.as<sol::table>()));
	}
}

sol::table ax::lua::bindings::create_shape_table(sol::state& state)
{
	register_render_pass(state);

	state.new_usertype<LuaShapeList>
	(
		"shape_list",
		sol::constructors<LuaShapeList()>(),

		"add",
		[](LuaShapeList& list, const sol::table& description) -> std::size_t
		{
			list.shapes.push_back(shape_from_table(description));
			return list.shapes.size();
		},
		"set",
		[](LuaShapeList& list, std::size_t index, const sol::table& description)
		{
			shape_at(list, index) = shape_from_table(description);
		},
		"remove",
		[](LuaShapeList& list, std::size_t index)
		{
			shape_at(list, index);
			list.shapes.erase(list.shapes.begin() + static_cast<std::ptrdiff_t>(index - 1));
		},
		"clear", [](LuaShapeList& list) { list.shapes.clear(); },
		"reserve", [](LuaShapeList& list, std::size_t count) { list.shapes.reserve(count); },
		"size", [](const LuaShapeList& list) { return list.shapes.size(); },
		sol::meta_function::length, [](const LuaShapeList& list) { return list.shapes.size(); },

		// Fast per-shape updates that avoid re-parsing a whole description each frame.
		// For lines the position is the start point; the end point moves with it.
		"set_position",
		[](LuaShapeList& list, std::size_t index, float x, float y)
		{
			std::visit([x, y](auto& shape)
			{
				if constexpr (std::is_same_v<std::decay_t<decltype(shape)>, ax::Line>)
				{
					const glm::vec2 offset{ glm::vec2{ x, y } - shape.start };
					shape.start += offset;
					shape.end += offset;
				}
				else
				{
					shape.position = { x, y };
				}
			}, shape_at(list, index));
		},
		"get_position",
		[](LuaShapeList& list, std::size_t index) -> std::tuple<float, float>
		{
			return std::visit([](const auto& shape) -> std::tuple<float, float>
			{
				if constexpr (std::is_same_v<std::decay_t<decltype(shape)>, ax::Line>)
					return { shape.start.x, shape.start.y };
				else
					return { shape.position.x, shape.position.y };
			}, shape_at(list, index));
		},
		"set_rotation",
		[](LuaShapeList& list, std::size_t index, float rotation)
		{
			std::visit([rotation](auto& shape) { shape.rotation = rotation; }, shape_at(list, index));
		},
		"set_z",
		[](LuaShapeList& list, std::size_t index, float z)
		{
			std::visit([z](auto& shape) { shape.z = z; }, shape_at(list, index));
		},
		"set_fill",
		[](LuaShapeList& list, std::size_t index, float r, float g, float b, sol::optional<float> a)
		{
			const auto colour{ rgba(r, g, b, a) };
			std::visit([&colour](auto& shape) { shape.fill = colour; }, shape_at(list, index));
		},
		"set_outline",
		[](LuaShapeList& list, std::size_t index, float thickness, float r, float g, float b, sol::optional<float> a)
		{
			const ax::ShapeOutline outline{ .colour = rgba(r, g, b, a), .thickness = thickness };
			std::visit([&outline](auto& shape) { shape.outline = outline; }, shape_at(list, index));
		}
	);

	auto shapes{ state.create_table() };

	shapes["list"] = []() { return LuaShapeList{}; };

	shapes["cap"] = state.create_table_with
	(
		"butt", "butt",
		"square", "square",
		"round", "round"
	);

	// Draws immediately into the pass; everything passed in a single call is batched together.
	// Accepts a shape_list, a single shape description or an array of shape descriptions.
	shapes["draw"] =
		[](wgpu::RenderPassEncoder& pass, const sol::object& value)
		{
			if (value.is<LuaShapeList>())
			{
				ax::ShapeRenderer::draw(pass, value.as<LuaShapeList>().shapes);
				return;
			}
			if (value.get_type() != sol::type::table)
				throw sol::error("shapes.draw expects a shape_list or shape description table.");

			static ax::ShapeList scratch;
			scratch.clear();
			shapes_from_table(value.as<sol::table>(), scratch);
			ax::ShapeRenderer::draw(pass, scratch);
		};

	// Queues shapes to be drawn after the transparent sprite composite.
	shapes["draw_after_sprites"] =
		[](const sol::object& value)
		{
			static ax::ShapeList scratch;
			scratch.clear();
			if (value.is<LuaShapeList>())
				scratch = value.as<LuaShapeList>().shapes;
			else if (value.get_type() == sol::type::table)
				shapes_from_table(value.as<sol::table>(), scratch);
			else
				throw sol::error("shapes.draw_after_sprites expects a shape_list or shape description table.");

			for (auto& shape : scratch)
				ax::DebugShapes::add(std::move(shape));
		};

	shapes["stats"] = &stats_table;

	return shapes;
}

void ax::lua::bindings::setup_shape_bindings(ax::Application&, sol::state& state)
{
	auto app_table{ state["app"].get<sol::table>() };
	app_table["shapes"] = create_shape_table(state);
}
