#include "axeng/core/audio/dynamic_music.h"

#include "miniaudio.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <mutex>
#include <random>
#include <utility>
#include <variant>

namespace
{
	using namespace ax::audio;

	constexpr std::array<std::string_view, 8> s_roles{ "ambient", "light", "heavy", "peak", "boss", "build", "choke", "stinger" };
	constexpr std::size_t s_max_voices{ 12 }, s_max_layers{ 3 }, s_max_scenes{ 64 };
	constexpr double s_longest_clip{ 180.0 }; // seconds
	// What is cut off mid-flow goes in this long. What takes over starts all but at once, or its first beat would be dulled.
	constexpr float s_cut_seconds{ 0.02f }, s_start_seconds{ 0.002f };
	constexpr double s_least_notice{ 0.005 }; // seconds before a boundary that is still soon enough to use it

	// Just enough JSON for a manifest.
	struct Json
	{
		using List = std::vector<Json>;
		using Fields = std::vector<std::pair<std::string, Json>>;
		std::variant<std::monostate, bool, double, std::string, List, Fields> value{};

		const Json* find(std::string_view key) const noexcept
		{
			if (const auto* fields{ std::get_if<Fields>(&value) }) for (const auto& [name, one] : *fields) if (name == key) return &one;
			return nullptr;
		}
		const List* list() const noexcept { return std::get_if<List>(&value); }
		bool is_object() const noexcept { return std::holds_alternative<Fields>(value); }
		double number(std::string_view key, double otherwise) const noexcept
		{
			const auto* found{ find(key) };
			const auto* number{ found ? std::get_if<double>(&found->value) : nullptr };
			return number && std::isfinite(*number) ? *number : otherwise;
		}
		int whole(std::string_view key, int otherwise) const noexcept { return static_cast<int>(std::clamp(number(key, otherwise), 0.0, 1000.0)); }
		std::string word(std::string_view key) const
		{
			const auto* found{ find(key) };
			const auto* word{ found ? std::get_if<std::string>(&found->value) : nullptr };
			return word ? *word : std::string{};
		}
	};

	class JsonReader
	{
	public:
		explicit JsonReader(std::string_view text) : m_text{ text } {}
		std::optional<Json> read()
		{
			auto out{ value(0) };
			skip();
			return m_at == m_text.size() ? std::move(out) : std::nullopt;
		}

	private:
		void skip() noexcept { while (m_at < m_text.size() && (m_text[m_at] == ' ' || m_text[m_at] == '\t' || m_text[m_at] == '\n' || m_text[m_at] == '\r')) ++m_at; }
		bool take(std::string_view token) noexcept
		{
			skip();
			if (!m_text.substr(m_at).starts_with(token)) return false;
			m_at += token.size();
			return true;
		}
		std::optional<std::string> string()
		{
			if (!take("\"")) return std::nullopt;
			std::string out{};
			while (m_at < m_text.size())
			{
				const char c{ m_text[m_at++] };
				if (c == '"') return out;
				if (c != '\\') { out.push_back(c); continue; }
				if (m_at >= m_text.size()) break;
				switch (const char escaped{ m_text[m_at++] }; escaped)
				{
				case 'n': out.push_back('\n'); break;
				case 't': out.push_back('\t'); break;
				case 'r': out.push_back('\r'); break;
				case 'b': case 'f': break;
				case 'u': if (m_text.size() - m_at < 4) return std::nullopt; m_at += 4; out.push_back('?'); break; // names are plain text
				default: out.push_back(escaped); break;
				}
			}
			return std::nullopt;
		}
		std::optional<Json> value(int depth)
		{
			if (depth > 16) return std::nullopt;
			if (take("{"))
			{
				Json::Fields fields{};
				if (take("}")) return Json{ std::move(fields) };
				do
				{
					auto key{ string() };
					if (!key || !take(":")) return std::nullopt;
					auto one{ value(depth + 1) };
					if (!one) return std::nullopt;
					fields.emplace_back(std::move(*key), std::move(*one));
				}
				while (take(","));
				return take("}") ? std::optional{ Json{ std::move(fields) } } : std::nullopt;
			}
			if (take("["))
			{
				Json::List list{};
				if (take("]")) return Json{ std::move(list) };
				do
				{
					auto one{ value(depth + 1) };
					if (!one) return std::nullopt;
					list.push_back(std::move(*one));
				}
				while (take(","));
				return take("]") ? std::optional{ Json{ std::move(list) } } : std::nullopt;
			}
			if (take("true")) return Json{ true };
			if (take("false")) return Json{ false };
			if (take("null")) return Json{};
			if (m_at < m_text.size() && m_text[m_at] == '"')
			{
				auto word{ string() };
				return word ? std::optional{ Json{ std::move(*word) } } : std::nullopt;
			}
			double number{};
			const auto [end, problem]{ std::from_chars(m_text.data() + m_at, m_text.data() + m_text.size(), number) };
			if (problem != std::errc{}) return std::nullopt;
			m_at = static_cast<std::size_t>(end - m_text.data());
			return Json{ number };
		}

		std::string_view m_text{};
		std::size_t m_at{};
	};

	std::optional<MusicGrid> grid_from_name(std::string_view name) noexcept
	{
		if (name == "beat") return MusicGrid::Beat;
		if (name == "half_bar") return MusicGrid::HalfBar;
		if (name == "bar") return MusicGrid::Bar;
		if (name == "phrase") return MusicGrid::Phrase;
		return std::nullopt;
	}

	std::optional<std::vector<std::int16_t>> decode_stereo(const std::vector<std::uint8_t>& encoded, std::uint32_t sampleRate)
	{
		if (encoded.empty()) return std::nullopt;
		ma_decoder decoder{};
		const auto config{ ma_decoder_config_init(ma_format_s16, 2, sampleRate) };
		if (ma_decoder_init_memory(encoded.data(), encoded.size(), &config, &decoder) != MA_SUCCESS) return std::nullopt;
		std::vector<std::int16_t> samples{};
		std::array<std::int16_t, 8192> chunk{};
		const auto most{ static_cast<std::size_t>(s_longest_clip * sampleRate) * 2 };
		for (;;)
		{
			ma_uint64 read{};
			ma_decoder_read_pcm_frames(&decoder, chunk.data(), chunk.size() / 2, &read);
			if (read == 0) break;
			samples.insert(samples.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(read * 2));
			if (samples.size() > most) break;
		}
		ma_decoder_uninit(&decoder);
		if (samples.empty() || samples.size() > most) return std::nullopt;
		return samples;
	}

	struct Glide
	{
		float value{ 1.0f }, target{ 1.0f }, step{};
		std::uint32_t left{};

		void to(float wanted, std::uint32_t frames) noexcept
		{
			target = wanted;
			left = frames;
			if (frames == 0) value = wanted;
			else step = (wanted - value) / static_cast<float>(frames);
		}
		float tick() noexcept
		{
			if (left > 0)
			{
				value += step;
				if (--left == 0) value = target;
			}
			return value;
		}
	};
}

std::string_view ax::audio::music_role_name(MusicRole role) noexcept
{
	const auto index{ static_cast<std::size_t>(role) };
	return index < s_roles.size() ? s_roles[index] : std::string_view{};
}

std::optional<ax::audio::MusicRole> ax::audio::music_role_from_name(std::string_view name) noexcept
{
	const auto found{ std::ranges::find(s_roles, name) };
	if (found == s_roles.end()) return std::nullopt;
	return static_cast<MusicRole>(found - s_roles.begin());
}

std::shared_ptr<const ax::audio::MusicPack> ax::audio::load_music_pack(const MusicFileReader& read, std::uint32_t sampleRate, std::string& error)
{
	error.clear();
	const auto fail{ [&error](std::string why) { error = std::move(why); return nullptr; } };
	if (sampleRate < 8000 || sampleRate > 192000) return fail("the sample rate is out of range");
	const auto manifest{ read("track.json") };
	if (!manifest) return fail("there is no track.json");
	const auto json{ JsonReader{ { reinterpret_cast<const char*>(manifest->data()), manifest->size() } }.read() };
	if (!json || !json->is_object()) return fail("track.json is not a JSON object");

	auto pack{ std::make_shared<MusicPack>() };
	pack->name = json->word("name");
	pack->tempo = json->number("tempo", 0.0);
	pack->numerator = json->whole("numerator", 4);
	pack->denominator = json->whole("denominator", 4);
	pack->sampleRate = sampleRate;
	if (!(pack->tempo >= 20.0 && pack->tempo <= 400.0) || pack->numerator < 1 || pack->numerator > 32 || pack->denominator < 1 || pack->denominator > 32)
		return fail("its tempo or time signature is out of range");

	const auto* scenesField{ json->find("scenes") };
	const auto* scenes{ scenesField ? scenesField->list() : nullptr };
	if (!scenes || scenes->empty() || scenes->size() > s_max_scenes) return fail("it has no scenes, or too many");
	for (const auto& one : *scenes)
	{
		if (!one.is_object()) return fail("a scene is not an object");
		MusicScene scene{ .id = one.word("id") };
		const auto role{ music_role_from_name(one.word("role")) };
		if (scene.id.empty() || !role) return fail("scene '" + scene.id + "' has no id, or a role that is not known");
		scene.role = *role;
		scene.bars = one.whole("bars", 0);
		if (scene.bars < 1 || scene.bars > 64) return fail("scene '" + scene.id + "' has no bars, or too many");
		scene.exitGrid = grid_from_name(one.word("exit_grid")).value_or(MusicGrid::Bar);
		// A state has to go on for as long as it is wanted, and a bridge must not.
		scene.loop = static_cast<std::size_t>(scene.role) < music_states;
		scene.body = static_cast<std::size_t>(std::llround(pack->frames_per_bar() * scene.bars));
		if (static_cast<double>(scene.body) > s_longest_clip * sampleRate) return fail("scene '" + scene.id + "' is too long");

		std::vector<std::string> files{};
		if (const auto* stems{ one.find("stems") }; stems && stems->is_object()) files = { stems->word("base"), stems->word("rhythm"), stems->word("lead") };
		else files = { one.word("file") };
		for (const auto& file : files)
		{
			// Only ever a file beside track.json.
			if (file.empty() || file.find_first_of("/\\:") != std::string::npos) return fail("scene '" + scene.id + "' has a file with no name, or a path");
			const auto encoded{ read(file) };
			auto samples{ encoded ? decode_stereo(*encoded, sampleRate) : std::nullopt };
			if (!samples) return fail("'" + file + "' is missing or cannot be decoded");
			// Resampling may gain or lose a frame or two. Anything more is not the length it says it is, and would drift.
			const auto frames{ samples->size() / 2 };
			if (frames + 64 < scene.body || (scene.loop && frames > scene.body + 64)) return fail("'" + file + "' is not " + std::to_string(scene.bars) + " bars long");
			if (scene.loop || frames < scene.body) samples->resize(scene.body * 2);
			scene.layers.push_back(std::move(*samples));
		}
		pack->scenes.push_back(std::move(scene));
	}
	if (std::ranges::none_of(pack->scenes, &MusicScene::loop)) return fail("it has nothing that goes on");

	const auto* transitionsField{ json->find("transitions") };
	if (const auto* transitions{ transitionsField ? transitionsField->list() : nullptr })
		for (const auto& one : *transitions)
		{
			if (!one.is_object()) return fail("a transition is not an object");
			const auto from{ music_role_from_name(one.word("from")) }, to{ music_role_from_name(one.word("to")) };
			if (!from || !to) return fail("a transition is from or to a role that is not known");
			MusicTransition transition{ .from = *from, .to = *to, .grid = grid_from_name(one.word("grid")).value_or(MusicGrid::Bar) };
			if (const auto bridge{ one.word("bridge") }; !bridge.empty())
			{
				const auto found{ std::ranges::find(pack->scenes, bridge, &MusicScene::id) };
				if (found == pack->scenes.end() || found->loop) return fail("'" + bridge + "' is no bridge");
				transition.bridge = static_cast<int>(found - pack->scenes.begin());
			}
			pack->transitions.push_back(transition);
		}
	return pack;
}

struct ax::audio::DynamicMusicPlayer::Impl
{
	struct Voice
	{
		std::shared_ptr<const MusicPack> pack{};
		const MusicScene* scene{};
		std::size_t position{};
		Glide gain{};
		bool ending{}; // gone once it is silent
		bool leads{};  // the scene that keeps time, and not a stinger or what still rings
	};

	explicit Impl(std::uint64_t seed) : random{ static_cast<std::mt19937::result_type>(seed ^ seed >> 32) }
	{
		voices.reserve(s_max_voices);
		last.fill(-1);
	}

	mutable std::mutex mutex{};
	std::mt19937 random;
	std::shared_ptr<const MusicPack> pack{};
	std::vector<std::shared_ptr<const MusicPack>> former{}; // kept so that the audio thread is never the one to free them
	std::vector<Voice> voices{};
	std::array<int, music_states> last{}; // the scene each state played last
	std::array<Glide, s_max_layers> layers{};
	Glide level{};
	MusicRole state{ MusicRole::Ambient };
	float startFade{};

	int current{ -1 };
	bool bridging{};
	std::size_t position{}; // in the current scene, in frames
	struct Change { std::size_t at{}; int bridge{ -1 }; };
	std::optional<Change> change{};
	std::optional<std::size_t> strikeIn{}; // frames

	std::uint32_t frames_for(float seconds) const noexcept
	{
		return pack && seconds > 0.0f ? static_cast<std::uint32_t>(std::min(seconds, 60.0f) * static_cast<float>(pack->sampleRate)) : 0u;
	}

	bool has(MusicRole role) const noexcept { return std::ranges::any_of(pack->scenes, [role](const MusicScene& scene) { return scene.role == role; }); }

	MusicRole nearest(MusicRole wanted) const noexcept
	{
		for (int role{ static_cast<int>(wanted) }; role >= 0; --role) if (has(static_cast<MusicRole>(role))) return static_cast<MusicRole>(role);
		for (auto role{ static_cast<std::size_t>(wanted) + 1 }; role < music_states; ++role) if (has(static_cast<MusicRole>(role))) return static_cast<MusicRole>(role);
		return wanted;
	}

	// Any of the role's scenes but the one it played last, unless that is all there is.
	int pick(MusicRole role) noexcept
	{
		auto& before{ last[static_cast<std::size_t>(role)] };
		int count{}, only{ -1 };
		for (int i{}; i < static_cast<int>(pack->scenes.size()); ++i)
		{
			if (pack->scenes[static_cast<std::size_t>(i)].role != role) continue;
			if (i == before) { if (only < 0) only = i; continue; }
			++count;
			if (random() % static_cast<unsigned>(count) == 0) only = i;
		}
		before = only;
		return only;
	}

	void add_voice(int scene, bool leads, float fade) noexcept
	{
		// Full only if somebody changes their mind many times a second: the oldest goes.
		if (voices.size() >= s_max_voices) voices.erase(voices.begin());
		Voice voice{ .pack = pack, .scene = &pack->scenes[static_cast<std::size_t>(scene)], .leads = leads };
		voice.gain.value = 0.0f;
		voice.gain.to(1.0f, frames_for(fade));
		voices.push_back(std::move(voice));
	}

	void start(int scene, bool asBridge) noexcept
	{
		for (auto& voice : voices)
		{
			if (!voice.leads) continue;
			voice.leads = false;
			// What plays once and has had its say is left to ring.
			if (!voice.scene->loop && voice.position >= voice.scene->body) continue;
			voice.ending = true;
			voice.gain.to(0.0f, std::max(frames_for(s_cut_seconds), 1u));
		}
		add_voice(scene, true, std::max(startFade, s_start_seconds));
		startFade = 0.0f;
		current = scene;
		bridging = asBridge;
		position = 0;
		plan();
	}

	std::size_t next_on(MusicGrid grid) const noexcept
	{
		const auto& scene{ pack->scenes[static_cast<std::size_t>(current)] };
		const double bar{ pack->frames_per_bar() };
		const double step{ grid == MusicGrid::Beat ? pack->frames_per_beat() : grid == MusicGrid::HalfBar ? bar * 0.5 : grid == MusicGrid::Bar ? bar : bar * 2.0 };
		const double soonest{ static_cast<double>(position) + s_least_notice * pack->sampleRate };
		return std::min(static_cast<std::size_t>(std::llround(std::ceil(soonest / step) * step)), scene.body);
	}

	const MusicTransition* rule(MusicRole from, MusicRole to) const noexcept
	{
		const auto found{ std::ranges::find_if(pack->transitions, [&](const MusicTransition& one) { return one.from == from && one.to == to; }) };
		return found != pack->transitions.end() ? &*found : nullptr;
	}

	// When to leave the current scene for the state that is wanted, and by way of what.
	void plan() noexcept
	{
		change.reset();
		if (!pack || current < 0) return;
		const auto& scene{ pack->scenes[static_cast<std::size_t>(current)] };
		const auto wanted{ nearest(state) };
		if (bridging)
		{
			// A build leads to whatever is wanted when it ends. A choke is cut short if it all starts again.
			if (scene.role != MusicRole::Choke || wanted == MusicRole::Ambient || wanted == nearest(MusicRole::Ambient)) return;
			const auto* found{ rule(MusicRole::Ambient, wanted) };
			change = Change{ next_on(found ? found->grid : MusicGrid::HalfBar), found ? found->bridge : -1 };
			return;
		}
		if (wanted == scene.role) return;
		if (const auto* found{ rule(scene.role, state) }) change = Change{ next_on(found->grid), found->bridge };
		else if (state == MusicRole::Ambient && wanted < scene.role)
		{
			// An ending is an ending, whether or not the pack has somewhere quiet to go from there.
			const auto choke{ std::ranges::find(pack->scenes, MusicRole::Choke, &MusicScene::role) };
			change = Change{ next_on(MusicGrid::HalfBar), choke != pack->scenes.end() ? static_cast<int>(choke - pack->scenes.begin()) : -1 };
		}
		else if (const auto* near{ rule(scene.role, wanted) }) change = Change{ next_on(near->grid), near->bridge };
		// Easing off, it finishes what it was saying.
		else change = Change{ next_on(wanted < scene.role ? MusicGrid::Phrase : scene.exitGrid) };
	}

	// At the end of the current scene, or where it is to be left.
	void turn() noexcept
	{
		if (change && change->bridge >= 0) { start(change->bridge, true); return; }
		const auto wanted{ nearest(state) };
		const auto next{ pick(change || bridging ? wanted : pack->scenes[static_cast<std::size_t>(current)].role) };
		if (next == current && !change) { position = 0; return; } // it goes round by itself
		start(next, false);
	}

	void mix(float* out, std::uint32_t frames) noexcept
	{
		for (std::uint32_t f{}; f < frames; ++f)
		{
			const float whole{ level.tick() / 32768.0f };
			std::array<float, s_max_layers> gains{};
			for (std::size_t i{}; i < gains.size(); ++i) gains[i] = layers[i].tick();
			float left{}, right{};
			for (auto& voice : voices)
			{
				const auto& scene{ *voice.scene };
				float l{}, r{};
				bool any{};
				for (std::size_t i{}; i < scene.layers.size(); ++i)
				{
					const auto& samples{ scene.layers[i] };
					if (voice.position * 2 + 1 >= samples.size()) continue;
					any = true;
					const float gain{ scene.layers.size() > 1 ? gains[i] : 1.0f };
					l += static_cast<float>(samples[voice.position * 2]) * gain;
					r += static_cast<float>(samples[voice.position * 2 + 1]) * gain;
				}
				const float gain{ voice.gain.tick() };
				left += l * gain;
				right += r * gain;
				++voice.position;
				if (scene.loop && voice.position >= scene.body) voice.position = 0;
				else if (!any && voice.position >= scene.body) voice.ending = true, voice.gain.to(0.0f, 0);
			}
			out[f * 2] = left * whole;
			out[f * 2 + 1] = right * whole;
		}
		std::erase_if(voices, [](const Voice& voice) { return voice.ending && voice.gain.left == 0; });
	}
};

ax::audio::DynamicMusicPlayer::DynamicMusicPlayer(std::uint64_t seed) : m_impl{ std::make_unique<Impl>(seed) } {}
ax::audio::DynamicMusicPlayer::~DynamicMusicPlayer() = default;

void ax::audio::DynamicMusicPlayer::set_pack(std::shared_ptr<const MusicPack> pack, float fade)
{
	auto& s{ *m_impl };
	const std::lock_guard lock{ s.mutex };
	if (pack == s.pack) return;
	const auto frames{ std::max(s.frames_for(fade), 32u) };
	for (auto& voice : s.voices)
	{
		voice.leads = false;
		voice.ending = true;
		voice.gain.to(0.0f, frames);
	}
	std::erase_if(s.former, [](const auto& one) { return one.use_count() == 1; });
	if (s.pack) s.former.push_back(std::move(s.pack));
	s.pack = std::move(pack);
	s.startFade = fade;
	s.current = -1;
	s.bridging = false;
	s.position = 0;
	s.change.reset();
	s.strikeIn.reset();
	s.last.fill(-1);
}

void ax::audio::DynamicMusicPlayer::set_state(MusicRole state)
{
	if (static_cast<std::size_t>(state) >= music_states) return;
	auto& s{ *m_impl };
	const std::lock_guard lock{ s.mutex };
	if (state == s.state) return;
	s.state = state;
	s.plan();
}

void ax::audio::DynamicMusicPlayer::set_level(float gain, float seconds)
{
	auto& s{ *m_impl };
	const std::lock_guard lock{ s.mutex };
	if (std::isfinite(gain)) s.level.to(std::clamp(gain, 0.0f, 4.0f), s.frames_for(seconds));
}

void ax::audio::DynamicMusicPlayer::set_layer(std::size_t layer, float gain, float seconds)
{
	auto& s{ *m_impl };
	const std::lock_guard lock{ s.mutex };
	if (layer < s.layers.size() && std::isfinite(gain)) s.layers[layer].to(std::clamp(gain, 0.0f, 4.0f), s.frames_for(seconds));
}

bool ax::audio::DynamicMusicPlayer::strike()
{
	auto& s{ *m_impl };
	const std::lock_guard lock{ s.mutex };
	if (!s.pack || s.current < 0 || !s.has(MusicRole::Stinger)) return false;
	const double eighth{ s.pack->frames_per_beat() * 0.5 }, at{ static_cast<double>(s.position) };
	if (!s.strikeIn) s.strikeIn = static_cast<std::size_t>(std::llround(std::ceil(at / eighth) * eighth - at));
	return true;
}

ax::audio::DynamicMusicPlayer::Status ax::audio::DynamicMusicPlayer::status() const
{
	const auto& s{ *m_impl };
	const std::lock_guard lock{ s.mutex };
	Status out{ .state = s.state, .level = s.level.value };
	if (!s.pack) return out;
	out.pack = s.pack->name;
	if (s.current < 0) return out;
	out.scene = s.pack->scenes[static_cast<std::size_t>(s.current)].id;
	out.bridging = s.bridging;
	const double beats{ static_cast<double>(s.position) / s.pack->frames_per_beat() }, each{ s.pack->frames_per_bar() / s.pack->frames_per_beat() };
	out.bar = static_cast<int>(beats / each) + 1;
	out.beat = static_cast<int>(std::fmod(beats, each)) + 1;
	out.leaving = s.change.has_value();
	if (s.change) out.changesIn = static_cast<float>(s.change->at - std::min(s.position, s.change->at)) / static_cast<float>(s.pack->sampleRate);
	return out;
}

bool ax::audio::DynamicMusicPlayer::read(float* stereo, std::uint32_t frames) noexcept
{
	auto& s{ *m_impl };
	const std::lock_guard lock{ s.mutex };
	for (std::uint32_t done{}; done < frames;)
	{
		if (s.pack && s.current < 0) s.start(s.pick(s.nearest(s.state)), false);
		std::size_t run{ frames - done };
		if (s.current >= 0)
		{
			const auto end{ s.change ? s.change->at : s.pack->scenes[static_cast<std::size_t>(s.current)].body };
			if (s.position >= end) { s.turn(); continue; }
			run = std::min(run, end - s.position);
			if (s.strikeIn)
			{
				if (*s.strikeIn == 0)
				{
					int count{}, chosen{ -1 };
					for (int i{}; i < static_cast<int>(s.pack->scenes.size()); ++i)
						if (s.pack->scenes[static_cast<std::size_t>(i)].role == MusicRole::Stinger && s.random() % static_cast<unsigned>(++count) == 0) chosen = i;
					if (chosen >= 0) s.add_voice(chosen, false, 0.0f);
					s.strikeIn.reset();
				}
				else
				{
					run = std::min(run, *s.strikeIn);
					*s.strikeIn -= run;
				}
			}
		}
		s.mix(stereo + static_cast<std::size_t>(done) * 2, static_cast<std::uint32_t>(run));
		s.position += run;
		done += static_cast<std::uint32_t>(run);
	}
	return true;
}
