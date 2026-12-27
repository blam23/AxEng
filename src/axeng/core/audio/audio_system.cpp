#include "axeng/core/audio/audio_system.h"

#include "axeng/core/audio/music.h"
#include "axeng/core/content_hash.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <map>
#include <mutex>
#include <numbers>
#include <random>
#include <type_traits>
#include <variant>

#include "miniaudio.h"
#include "spdlog/spdlog.h"

namespace
{
	// Bus names by id: the built-in ones, then those registered. Slots are filled once and never move, so a name read
	// from a slot below the count is stable.
	struct BusRegistry
	{
		std::mutex mutex{};
		std::array<std::string, ax::audio::max_buses> names{ "master", "sfx", "ui", "music" };
		std::atomic<std::size_t> count{ 4 };
	};

	BusRegistry& bus_registry()
	{
		static BusRegistry registry{};
		return registry;
	}

	bool valid_bus(ax::audio::Bus bus) noexcept
	{
		return bus != ax::audio::Bus::Master && static_cast<std::size_t>(bus) < ax::audio::bus_count();
	}

	constexpr std::size_t s_max_voices{ 64 };
	constexpr std::uint32_t s_max_variants{ 32 };
	// Bump when the sound synths change what they render for the same definition, so cached renders are redone.
	constexpr std::uint32_t s_sound_render_version{ 1 };
	// Bump when arrangement voices, effects or mixing change how the same arrangement sounds.
	constexpr std::uint32_t s_arrangement_render_version{ 1 };
	constexpr std::uint32_t s_chunk_frames{ 64 };
	constexpr float s_steal_fade{ 0.02f };
	constexpr float s_bus_ramp_seconds{ 0.03f };

	std::uint64_t mix_seed(std::uint64_t a, std::uint64_t b) noexcept
	{
		auto z{ a + 0x9E3779B97F4A7C15ull * (b + 1) };
		z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
		z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
		return z ^ (z >> 31);
	}

	struct Ramp
	{
		float value{ 0.0f };
		float target{ 0.0f };
		float step{ 0.0f };
		std::uint32_t remaining{ 0 };

		void set(float newTarget, std::uint32_t frames) noexcept
		{
			target = newTarget;
			if (frames == 0)
			{
				value = newTarget;
				remaining = 0;
				step = 0.0f;
				return;
			}
			remaining = frames;
			step = (target - value) / static_cast<float>(frames);
		}

		float tick() noexcept
		{
			if (remaining > 0)
			{
				value += step;
				if (--remaining == 0)
					value = target;
			}
			return value;
		}

		void advance(std::uint32_t frames) noexcept
		{
			if (frames >= remaining)
			{
				value = target;
				remaining = 0;
			}
			else
			{
				value += step * static_cast<float>(frames);
				remaining -= frames;
			}
		}
	};

	using SampleBuffer = std::shared_ptr<const std::vector<float>>;
	using InstrumentVoice = std::variant<ax::audio::SynthInstrumentVoice, ax::audio::SamplerInstrumentVoice,
		ax::audio::FmInstrumentVoice>;

	template <typename Instrument>
	constexpr bool s_mono_instrument{ std::is_same_v<Instrument, ax::audio::SynthInstrumentVoice>
		|| std::is_same_v<Instrument, ax::audio::FmInstrumentVoice> };

	struct Voice
	{
		ax::audio::VoiceId id{};
		std::uint32_t soundId{};
		SampleBuffer buffer{};
		double position{ 0.0 };
		float pitch{ 1.0f };
		// The random pitch variation picked for this play; pitch is this times the caller's pitch.
		float pitchVariation{ 1.0f };
		// Gain is level * volume: level is the definition's volume with this play's random variation
		// applied (variation is kept so a live redefinition can rescale it), volume is the caller's.
		float level{ 1.0f };
		float variation{ 1.0f };
		float volume{ 1.0f };
		Ramp gain{};
		Ramp pan{};
		bool loop{ false };
		bool stereo{ false };
		bool stopping{ false };
		ax::audio::Bus bus{ ax::audio::Bus::Sfx };
		// The previous buffer while crossfading to a live-redefined one.
		SampleBuffer fadeFrom{};
		bool fadeStereo{ false };
		double fadePosition{ 0.0 };
		std::uint32_t fadeRemaining{ 0 };
		std::uint32_t fadeLength{ 0 };
		std::optional<InstrumentVoice> instrument{};
	};

	struct StereoReverb
	{
		static constexpr std::array<float, 4> s_delay_seconds{ 0.0297f, 0.0371f, 0.0411f, 0.0437f };

		void configure(const ax::audio::ReverbSettings& settings, std::uint32_t rate)
		{
			m_settings = settings;
			m_sampleRate = rate;
			for (std::size_t i{}; i < m_delays.size(); ++i)
			{
				if (!(settings.wet > 0.0f))
				{
					m_delays[i].clear();
					m_feedback[i] = 0.0f;
					continue;
				}
				const auto frames{ static_cast<std::size_t>(
					std::lround(s_delay_seconds[i] * static_cast<float>(rate))) };
				m_delays[i].assign(std::max<std::size_t>(frames, 1), 0.0f);
				m_feedback[i] = std::pow(0.001f, s_delay_seconds[i] / settings.decaySeconds);
			}
			reset();
		}

		void reset() noexcept
		{
			for (auto& delay : m_delays)
				std::ranges::fill(delay, 0.0f);
			m_positions.fill(0);
			m_damped.fill(0.0f);
			m_wet = 0.0f;
			m_wetRemaining = m_settings.wet > 0.0f
				? static_cast<std::uint32_t>(static_cast<float>(m_sampleRate) * 0.02f)
				: 0;
			m_wetStep = m_wetRemaining > 0
				? m_settings.wet / static_cast<float>(m_wetRemaining)
				: 0.0f;
		}

		void process(float inputLeft, float inputRight, float& outputLeft, float& outputRight) noexcept
		{
			if (!(m_settings.wet > 0.0f))
			{
				outputLeft = inputLeft;
				outputRight = inputRight;
				return;
			}

			std::array<float, 4> delayed{};
			for (std::size_t i{}; i < delayed.size(); ++i)
			{
				delayed[i] = m_delays[i][m_positions[i]];
				m_damped[i] = delayed[i] * (1.0f - m_settings.damping)
					+ m_damped[i] * m_settings.damping;
			}

			const std::array<float, 4> feedback
			{
				(m_damped[0] + m_damped[1] + m_damped[2] + m_damped[3]) * 0.5f,
				(m_damped[0] - m_damped[1] + m_damped[2] - m_damped[3]) * 0.5f,
				(m_damped[0] + m_damped[1] - m_damped[2] - m_damped[3]) * 0.5f,
				(m_damped[0] - m_damped[1] - m_damped[2] + m_damped[3]) * 0.5f,
			};
			const std::array<float, 4> input
			{
				(inputLeft + inputRight) * 0.5f,
				(inputLeft - inputRight) * 0.5f,
				(-inputLeft + inputRight) * 0.5f,
				(-inputLeft - inputRight) * 0.5f,
			};
			for (std::size_t i{}; i < m_delays.size(); ++i)
			{
				m_delays[i][m_positions[i]] = input[i] + feedback[i] * m_feedback[i];
				m_positions[i] = (m_positions[i] + 1) % m_delays[i].size();
			}

			const auto wetLeft{ (delayed[0] + delayed[1] - delayed[2] - delayed[3]) * 0.5f };
			const auto wetRight{ (delayed[0] - delayed[1] + delayed[2] - delayed[3]) * 0.5f };
			outputLeft = inputLeft + wetLeft * m_wet;
			outputRight = inputRight + wetRight * m_wet;
			if (m_wetRemaining > 0)
			{
				m_wet += m_wetStep;
				if (--m_wetRemaining == 0)
					m_wet = m_settings.wet;
			}
		}

		std::uint64_t tail_frames() const noexcept
		{
			if (!(m_settings.wet > 0.0f))
				return 0;
			return static_cast<std::uint64_t>(
				std::min(m_settings.decaySeconds * 3.0f, 10.0f) * static_cast<float>(m_sampleRate));
		}

	private:
		ax::audio::ReverbSettings m_settings{};
		std::array<std::vector<float>, 4> m_delays{};
		std::array<std::size_t, 4> m_positions{};
		std::array<float, 4> m_feedback{};
		std::array<float, 4> m_damped{};
		std::uint32_t m_sampleRate{};
		std::uint32_t m_wetRemaining{};
		float m_wet{};
		float m_wetStep{};
	};

	// Two delay lines swept in quadrature, so a centred sound spreads across the stereo field.
	struct StereoChorus
	{
		static constexpr float s_base_delay_seconds{ 0.009f };
		static constexpr float s_sweep_seconds{ 0.003f };
		static constexpr float s_rate_hz{ 0.7f };

		void configure(std::uint32_t rate)
		{
			m_sampleRate = static_cast<float>(rate);
			const auto frames{ static_cast<std::size_t>(
				std::ceil((s_base_delay_seconds + s_sweep_seconds) * m_sampleRate)) + 2 };
			m_left.assign(frames, 0.0f);
			m_right.assign(frames, 0.0f);
			reset();
		}

		bool enabled() const noexcept { return !m_left.empty(); }

		void reset() noexcept
		{
			std::ranges::fill(m_left, 0.0f);
			std::ranges::fill(m_right, 0.0f);
			m_position = 0;
			m_phase = 0.0f;
		}

		void process(float inputLeft, float inputRight, float& outputLeft, float& outputRight) noexcept
		{
			m_left[m_position] = inputLeft;
			m_right[m_position] = inputRight;
			const auto angle{ m_phase * 2.0f * std::numbers::pi_v<float> };
			outputLeft = read(m_left, s_base_delay_seconds + s_sweep_seconds * std::sin(angle));
			outputRight = read(m_right, s_base_delay_seconds + s_sweep_seconds * std::cos(angle));
			m_position = (m_position + 1) % m_left.size();
			m_phase += s_rate_hz / m_sampleRate;
			if (m_phase >= 1.0f)
				m_phase -= 1.0f;
		}

	private:
		float read(const std::vector<float>& line, float delaySeconds) const noexcept
		{
			const auto size{ line.size() };
			const auto delay{ delaySeconds * m_sampleRate };
			const auto whole{ static_cast<std::size_t>(delay) };
			const auto fraction{ delay - static_cast<float>(whole) };
			const auto newer{ line[(m_position + size - whole) % size] };
			const auto older{ line[(m_position + size - whole - 1) % size] };
			return newer + (older - newer) * fraction;
		}

		std::vector<float> m_left{};
		std::vector<float> m_right{};
		std::size_t m_position{};
		float m_sampleRate{};
		float m_phase{};
	};

	struct ArrangementVoice
	{
		std::optional<InstrumentVoice> instrument{};
		std::uint64_t noteOffFrame{};
		float leftPan{};
		float rightPan{};
		float chorusBlend{};
		float reverbSend{ 1.0f };
		bool noteOffSent{};
	};

	struct ArrangementPlayback
	{
		std::shared_ptr<const ax::audio::PreparedArrangement> arrangement{};
		std::string name{};
		std::array<ArrangementVoice, ax::audio::arrangement_max_voices> voices{};
		std::size_t nextNote{};
		std::uint64_t framePosition{};
		std::uint64_t tailRemaining{};
		Ramp gain{};
		Ramp tailGain{ .value = 1.0f, .target = 1.0f };
		StereoReverb reverb{};
		StereoChorus chorus{};
		bool active{};
		bool paused{};
		bool stopping{};
		bool draining{};
	};

	struct MusicStream
	{
		const ax::Music* music{ nullptr };
		ma_decoder decoder{};
		Ramp gain{};
		bool stopping{ false };
		bool finished{ false };
		bool decoderInitialised{ false };

		MusicStream() = default;
		MusicStream(const MusicStream&) = delete;
		MusicStream& operator=(const MusicStream&) = delete;

		~MusicStream()
		{
			if (decoderInitialised)
				ma_decoder_uninit(&decoder);
		}
	};

	struct StreamVoice
	{
		std::shared_ptr<ax::audio::AudioStream> stream{};
		ax::audio::Bus bus{ ax::audio::Bus::Music };
		Ramp gain{};
		bool stopping{};
		bool finished{};	// let go of on the main thread, so that the audio thread never frees one
	};

	struct SoundEntry
	{
		std::uint32_t id{};
		ax::audio::SoundDefinition definition{};
		std::vector<SampleBuffer> variants{};
		std::uint32_t lastVariant{ ~0u };
		std::chrono::steady_clock::time_point lastPlay{};
		bool played{ false };
		bool stereo{ false };
	};

	float soft_clip(float x) noexcept
	{
		constexpr float knee{ 0.9f };
		const auto mag{ std::abs(x) };
		if (mag <= knee)
			return x;
		const auto shaped{ knee + (1.0f - knee) * std::tanh((mag - knee) / (1.0f - knee)) };
		return std::copysign(shaped, x);
	}

	std::uint32_t seconds_to_frames(float seconds, std::uint32_t rate) noexcept
	{
		if (!(seconds > 0.0f))
			return 0;
		return static_cast<std::uint32_t>(std::min(seconds, 600.0f) * static_cast<float>(rate));
	}

	float sanitise(float value, float lo, float hi, float fallback) noexcept
	{
		return std::isfinite(value) ? std::clamp(value, lo, hi) : fallback;
	}

	// Linearly interpolated sample at a fractional position (which must be inside the buffer).
	float read_sample(const std::vector<float>& samples, double position, bool loop) noexcept
	{
		const auto size{ samples.size() };
		const auto i0{ std::min(static_cast<std::size_t>(position), size - 1) };
		const auto frac{ static_cast<float>(position - static_cast<double>(i0)) };
		const auto s0{ samples[i0] };
		const auto s1{ i0 + 1 < size ? samples[i0 + 1] : (loop ? samples[0] : 0.0f) };
		return s0 + (s1 - s0) * frac;
	}

	void read_stereo(const std::vector<float>& samples, double position, bool loop, float& outLeft, float& outRight) noexcept
	{
		const auto frames{ samples.size() / 2 };
		const auto i0{ std::min(static_cast<std::size_t>(position), frames - 1) };
		const auto frac{ static_cast<float>(position - static_cast<double>(i0)) };
		const auto i1{ i0 + 1 < frames ? i0 + 1 : (loop ? std::size_t{ 0 } : frames) };
		const auto l0{ samples[i0 * 2] };
		const auto r0{ samples[i0 * 2 + 1] };
		const auto l1{ i1 < frames ? samples[i1 * 2] : 0.0f };
		const auto r1{ i1 < frames ? samples[i1 * 2 + 1] : 0.0f };
		outLeft = l0 + (l1 - l0) * frac;
		outRight = r0 + (r1 - r0) * frac;
	}

	// Crossfade when a playing loop switches to a live-redefined buffer.
	constexpr float s_live_fade{ 0.03f };
}

struct ax::audio::AudioSystem::Impl
{
	explicit Impl(const Config& config)
		: rng{ static_cast<std::mt19937::result_type>(config.seed) }
		, musicRng{ static_cast<std::mt19937::result_type>(mix_seed(config.seed, 1)) }
	{
		busTargets.fill(1.0f);
		busGains.fill(1.0f);
		sampleRate = config.sampleRate == 0 ? 48000 : config.sampleRate;
		lastPump = std::chrono::steady_clock::now();

		if (!config.openDevice || config.manualMix)
		{
			virtualClock = !config.manualMix;
			return;
		}

		if (config.nullBackend)
		{
			const ma_backend backends[]{ ma_backend_null };
			if (ma_context_init(backends, 1, nullptr, &context) != MA_SUCCESS)
			{
				spdlog::warn("<Audio> Failed to create the null audio context, audio disabled");
				virtualClock = true;
				return;
			}
			contextOpen = true;
			nullBackend = true;
		}

		auto deviceConfig{ ma_device_config_init(ma_device_type_playback) };
		deviceConfig.playback.format = ma_format_f32;
		deviceConfig.playback.channels = 2;
		deviceConfig.sampleRate = config.sampleRate;
		deviceConfig.dataCallback = &Impl::data_callback;
		deviceConfig.pUserData = this;

		if (ma_device_init(contextOpen ? &context : nullptr, &deviceConfig, &device) != MA_SUCCESS)
		{
			spdlog::warn("<Audio> No audio output device available, audio disabled");
			virtualClock = true;
			return;
		}

		sampleRate = device.sampleRate;
		if (ma_device_start(&device) != MA_SUCCESS)
		{
			spdlog::warn("<Audio> Failed to start the audio output device, audio disabled");
			ma_device_uninit(&device);
			virtualClock = true;
			return;
		}

		deviceOpen = true;
		spdlog::info("<Audio> Opened '{}' at {} Hz", device.playback.name, sampleRate);
	}

	~Impl()
	{
		if (deviceOpen)
			ma_device_uninit(&device);
		if (contextOpen)
			ma_context_uninit(&context);
	}

	static void data_callback(ma_device* device, void* output, const void*, ma_uint32 frames)
	{
		static_cast<Impl*>(device->pUserData)->mix(static_cast<float*>(output), frames);
	}

	// Without a device, mixes the wall-clock time since the last call into a discarded buffer so voices
	// finish, stopped voices are cleaned up and playlists advance. Called on the main thread.
	void pump() noexcept
	{
		if (!virtualClock)
			return;
		const auto now{ std::chrono::steady_clock::now() };
		const auto elapsed{ std::chrono::duration<double>(now - lastPump).count() };
		lastPump = now;
		// Long stalls are clamped; sounds then just finish a little later than real time.
		auto frames{ static_cast<std::uint32_t>(std::min(elapsed, 0.25) * static_cast<double>(sampleRate)) };
		while (frames > 0)
		{
			const auto count{ std::min<std::uint32_t>(frames, static_cast<std::uint32_t>(pumpScratch.size() / 2)) };
			mix(pumpScratch.data(), count);
			frames -= count;
		}
	}

	bool virtualClock{ false };
	std::chrono::steady_clock::time_point lastPump{};
	std::array<float, 2048> pumpScratch{};

	// Everything below `mutex` is shared with the audio thread.
	std::mt19937 rng;
	std::map<std::string, SoundEntry> sounds{};
	std::uint32_t nextSoundId{ 1 };

	ma_context context{};
	ma_device device{};
	bool contextOpen{ false };
	bool nullBackend{ false };
	bool deviceOpen{ false };
	std::uint32_t sampleRate{ 48000 };

	mutable std::mutex mutex{};
	std::vector<Voice> voices{};
	VoiceId nextVoiceId{ 1 };
	std::map<std::string, std::shared_ptr<const PreparedArrangement>> arrangements{};
	std::array<ArrangementPlayback, 2> arrangementPlayers{};
	int currentArrangement{ -1 };
	std::array<float, max_buses> busTargets{};
	std::array<float, max_buses> busGains{};

	std::vector<StreamVoice> streams{};
	std::vector<std::unique_ptr<MusicStream>> music{};
	std::vector<const Music*> playlist{};
	std::vector<std::size_t> playlistOrder{};
	std::size_t playlistPosition{ 0 };
	PlaylistOptions playlistOptions{};
	bool playlistActive{ false };
	std::uint64_t gapRemaining{ 0 };
	bool waitingForGap{ false };
	const Music* lastTrack{ nullptr };
	bool musicPaused{ false };
	std::mt19937 musicRng;
	std::array<float, s_chunk_frames * 2> musicScratch{};

	std::uint32_t frames_for(float seconds) const noexcept { return seconds_to_frames(seconds, sampleRate); }

	float bus_gain(Bus bus) const noexcept
	{
		return busGains[static_cast<std::size_t>(Bus::Master)] * busGains[static_cast<std::size_t>(bus)];
	}

	Voice* find_voice(VoiceId id) noexcept
	{
		const auto it{ std::ranges::find(voices, id, &Voice::id) };
		return it != voices.end() ? &*it : nullptr;
	}

	void stop_voice(Voice& voice, float fade) noexcept
	{
		voice.stopping = true;
		voice.gain.set(0.0f, std::max<std::uint32_t>(frames_for(fade), 32));
	}

	void stop_arrangement_player(ArrangementPlayback& player, float fade) noexcept
	{
		if (!player.active)
			return;
		if (player.draining)
		{
			player.stopping = true;
			player.tailGain.set(0.0f, std::max<std::uint32_t>(frames_for(fade), 32));
			return;
		}
		if (player.stopping)
			return;
		player.stopping = true;
		player.paused = false;
		player.gain.set(0.0f, std::max<std::uint32_t>(frames_for(fade), 32));
		for (auto& voice : player.voices)
		{
			if (voice.instrument && !voice.noteOffSent)
			{
				std::visit([](auto& instrument) { instrument.note_off(); }, *voice.instrument);
				voice.noteOffSent = true;
			}
		}
	}

	void make_voice_room()
	{
		const auto active{ static_cast<std::size_t>(
			std::ranges::count_if(voices, [](const Voice& voice) { return !voice.stopping; })) };
		if (active < s_max_voices)
			return;

		auto victim{ std::ranges::find_if(voices, [](const Voice& voice) { return !voice.stopping && !voice.loop; }) };
		if (victim == voices.end())
			victim = std::ranges::find_if(voices, [](const Voice& voice) { return !voice.stopping; });
		if (victim != voices.end())
			stop_voice(*victim, s_steal_fade);
	}

	SampleBuffer render_variant(SoundEntry& entry, std::uint32_t index)
	{
		auto& slot{ entry.variants[index] };
		if (slot)
			return slot;

		const auto& def{ entry.definition };
		const SynthOptions options{ .loop = def.loop, .seed = mix_seed(def.seed, index + 1000) };
		if (def.fm)
		{
			const auto params{ index == 0 ? *def.fm : mutate_fm(*def.fm, def.mutation, mix_seed(def.seed, index)) };
			slot = std::make_shared<const std::vector<float>>(render_fm_sfx(params, options));
			return slot;
		}
		if (def.generator)
		{
			slot = std::make_shared<const std::vector<float>>(
				def.generator->render(index, def.mutation, mix_seed(def.seed, index), options));
			return slot;
		}
		const auto params{ index == 0 ? def.params : mutate(def.params, def.mutation, mix_seed(def.seed, index)) };
		slot = std::make_shared<const std::vector<float>>(synthesize(params, options));
		return slot;
	}

	// Picks the order the playlist will be played in. Never repeats the last track straight away.
	void build_playlist_order()
	{
		playlistOrder.resize(playlist.size());
		for (std::size_t i{}; i < playlistOrder.size(); ++i)
			playlistOrder[i] = i;
		if (playlistOptions.shuffle && playlistOrder.size() > 1)
		{
			std::ranges::shuffle(playlistOrder, musicRng);
			if (playlist[playlistOrder.front()] == lastTrack)
			{
				std::uniform_int_distribution<std::size_t> dist{ 1, playlistOrder.size() - 1 };
				std::swap(playlistOrder.front(), playlistOrder[dist(musicRng)]);
			}
		}
		playlistPosition = 0;
	}

	const Music* next_playlist_track()
	{
		if (playlist.empty())
			return nullptr;
		if (playlistPosition >= playlistOrder.size())
		{
			if (!playlistOptions.repeat && !playlistOrder.empty())
				return nullptr;
			build_playlist_order();
		}
		return playlist[playlistOrder[playlistPosition++]];
	}

	bool start_stream(const Music& track, float fade)
	{
		auto stream{ std::make_unique<MusicStream>() };
		stream->music = &track;
		const auto config{ ma_decoder_config_init(ma_format_f32, 2, sampleRate) };
		if (ma_decoder_init_memory(track.data().data(), track.data().size(), &config, &stream->decoder) != MA_SUCCESS)
		{
			spdlog::error("<Audio> Failed to decode music '{}'", track.asset_name());
			return false;
		}
		stream->decoderInitialised = true;
		stream->gain.value = fade > 0.0f ? 0.0f : 1.0f;
		stream->gain.set(1.0f, frames_for(fade));
		for (auto& other : music)
		{
			if (!other->stopping)
			{
				other->stopping = true;
				other->gain.set(0.0f, std::max<std::uint32_t>(frames_for(fade), 64));
			}
		}
		music.push_back(std::move(stream));
		lastTrack = &track;
		waitingForGap = false;
		return true;
	}

	void advance_playlist(float fade)
	{
		for (std::size_t attempt{}; attempt < playlist.size(); ++attempt)
		{
			const auto* track{ next_playlist_track() };
			if (track == nullptr)
				break;
			if (start_stream(*track, fade))
				return;
		}
		playlistActive = false;
	}

	void mix_voices(float* out, std::uint32_t frames) noexcept
	{
		const auto rateScale{ static_cast<double>(sfx_sample_rate) / static_cast<double>(sampleRate) };
		for (auto& voice : voices)
		{
			if (voice.instrument)
			{
				const auto busGain{ bus_gain(voice.bus) };
				const auto angle{ (std::clamp(voice.pan.value, -1.0f, 1.0f) + 1.0f)
					* std::numbers::pi_v<float> * 0.25f };
				const auto leftGain{ std::cos(angle) * std::numbers::sqrt2_v<float> * busGain };
				const auto rightGain{ std::sin(angle) * std::numbers::sqrt2_v<float> * busGain };
				voice.pan.advance(frames);

				for (std::uint32_t f{}; f < frames; ++f)
				{
					float leftSample{};
					float rightSample{};
					const auto playing{ std::visit([&](auto& instrument)
					{
						using Instrument = std::decay_t<decltype(instrument)>;
						if constexpr (s_mono_instrument<Instrument>)
						{
							float sample{};
							if (!instrument.next(sample))
								return false;
							leftSample = sample;
							rightSample = sample;
							return true;
						}
						else
							return instrument.next(leftSample, rightSample);
					}, *voice.instrument) };
					if (!playing)
					{
						voice.stopping = true;
						voice.gain.set(0.0f, 0);
						break;
					}

					const auto gain{ voice.gain.tick() };
					out[f * 2] += leftSample * gain * leftGain;
					out[f * 2 + 1] += rightSample * gain * rightGain;
				}
				continue;
			}

			const auto& samples{ *voice.buffer };
			const auto frameCount{ voice.stereo ? samples.size() / 2 : samples.size() };
			if (frameCount == 0)
			{
				voice.stopping = true;
				voice.gain.set(0.0f, 0);
				continue;
			}

			const auto busGain{ bus_gain(voice.bus) };
			const auto step{ rateScale * static_cast<double>(voice.pitch) };
			const auto panValue{ std::clamp(voice.pan.value, -1.0f, 1.0f) };
			float left{};
			float right{};
			if (voice.stereo)
			{
				// Balance control for stereo: full untouched width at pan 0.
				left = busGain * std::min(1.0f, 1.0f - panValue);
				right = busGain * std::min(1.0f, 1.0f + panValue);
			}
			else
			{
				const auto angle{ (panValue + 1.0f) * std::numbers::pi_v<float> * 0.25f };
				left = std::cos(angle) * std::numbers::sqrt2_v<float> * busGain;
				right = std::sin(angle) * std::numbers::sqrt2_v<float> * busGain;
			}
			voice.pan.advance(frames);

			for (std::uint32_t f{}; f < frames; ++f)
			{
				if (voice.position >= static_cast<double>(frameCount))
				{
					if (!voice.loop)
					{
						voice.stopping = true;
						voice.gain.set(0.0f, 0);
						break;
					}
					voice.position = std::fmod(voice.position, static_cast<double>(frameCount));
				}

				float sampleLeft{};
				float sampleRight{};
				if (voice.stereo)
				{
					read_stereo(samples, voice.position, voice.loop, sampleLeft, sampleRight);
				}
				else
				{
					sampleLeft = read_sample(samples, voice.position, voice.loop);
					sampleRight = sampleLeft;
				}
				if (voice.fadeRemaining > 0)
				{
					const auto& old{ *voice.fadeFrom };
					const auto oldFrames{ voice.fadeStereo ? old.size() / 2 : old.size() };
					if (oldFrames > 0)
					{
						voice.fadePosition = std::fmod(voice.fadePosition, static_cast<double>(oldFrames));
						const auto t{ static_cast<float>(voice.fadeRemaining) / static_cast<float>(voice.fadeLength) };
						float oldLeft{};
						float oldRight{};
						if (voice.fadeStereo)
						{
							read_stereo(old, voice.fadePosition, true, oldLeft, oldRight);
						}
						else
						{
							oldLeft = read_sample(old, voice.fadePosition, true);
							oldRight = oldLeft;
						}
						sampleLeft = sampleLeft * (1.0f - t) + oldLeft * t;
						sampleRight = sampleRight * (1.0f - t) + oldRight * t;
						voice.fadePosition += step;
					}
					if (--voice.fadeRemaining == 0)
						voice.fadeFrom.reset();
				}
				const auto gain{ voice.gain.tick() };
				out[f * 2] += sampleLeft * gain * left;
				out[f * 2 + 1] += sampleRight * gain * right;
				voice.position += step;
			}
		}

		std::erase_if(voices, [](const Voice& v) { return v.stopping && v.gain.remaining == 0 && v.gain.value <= 0.0f; });
	}

	void mix_music(float* out, std::uint32_t frames) noexcept
	{
		if (musicPaused)
			return;

		const auto busGain{ bus_gain(Bus::Music) };
		bool currentFinished{ false };
		for (auto& stream : music)
		{
			ma_uint64 read{};
			ma_decoder_read_pcm_frames(&stream->decoder, musicScratch.data(), frames, &read);
			for (ma_uint64 f{}; f < read; ++f)
			{
				const auto gain{ stream->gain.tick() * busGain };
				out[f * 2] += musicScratch[f * 2] * gain;
				out[f * 2 + 1] += musicScratch[f * 2 + 1] * gain;
			}
			if (read < frames)
			{
				stream->finished = true;
				if (!stream->stopping)
					currentFinished = true;
			}
		}

		std::erase_if(music, [](const std::unique_ptr<MusicStream>& s)
		{
			return s->finished || (s->stopping && s->gain.remaining == 0 && s->gain.value <= 0.0f);
		});

		if (currentFinished && playlistActive)
		{
			waitingForGap = true;
			gapRemaining = frames_for(playlistOptions.gap);
		}

		if (waitingForGap)
		{
			if (gapRemaining > frames)
				gapRemaining -= frames;
			else
				advance_playlist(0.0f);
		}
	}

	void mix_streams(float* out, std::uint32_t frames) noexcept
	{
		for (auto& voice : streams)
		{
			if (voice.finished || (musicPaused && voice.bus == Bus::Music))
				continue;
			const auto more{ voice.stream->read(musicScratch.data(), frames) };
			const auto busGain{ bus_gain(voice.bus) };
			for (std::uint32_t f{}; f < frames; ++f)
			{
				const auto gain{ voice.gain.tick() * busGain };
				out[f * 2] += musicScratch[f * 2] * gain;
				out[f * 2 + 1] += musicScratch[f * 2 + 1] * gain;
			}
			voice.finished = !more || (voice.stopping && voice.gain.remaining == 0);
		}
	}

	ArrangementVoice* start_arrangement_note(ArrangementPlayback& player,
		const PreparedArrangementNote& note) const noexcept
	{
		const auto slot{ std::ranges::find_if(player.voices, [](const ArrangementVoice& voice)
		{
			return !voice.instrument;
		}) };
		if (slot == player.voices.end())
			return nullptr;

		const auto& source{ player.arrangement->instruments[note.instrument] };
		std::visit([&](const auto& definition)
		{
			using Definition = std::decay_t<decltype(definition)>;
			if constexpr (std::is_same_v<Definition, SynthInstrumentDefinition>)
				slot->instrument.emplace(std::in_place_type<SynthInstrumentVoice>, definition,
					note.note, note.velocity, sampleRate);
			else if constexpr (std::is_same_v<Definition, FmInstrumentDefinition>)
				slot->instrument.emplace(std::in_place_type<FmInstrumentVoice>, definition,
					note.note, note.velocity, sampleRate);
			else
				slot->instrument.emplace(std::in_place_type<SamplerInstrumentVoice>, *source.sample,
					definition, note.note, note.velocity, sampleRate);
		}, source.definition);
		slot->noteOffFrame = note.noteOffFrame;
		slot->chorusBlend = source.chorusSend * 0.5f;
		slot->reverbSend = source.reverbSend;
		const auto angle{ (note.pan + 1.0f) * std::numbers::pi_v<float> * 0.25f };
		slot->leftPan = std::cos(angle) * std::numbers::sqrt2_v<float>;
		slot->rightPan = std::sin(angle) * std::numbers::sqrt2_v<float>;
		slot->noteOffSent = false;
		return &*slot;
	}

	void position_arrangement_player(ArrangementPlayback& player, std::uint64_t frame) noexcept
	{
		for (auto& voice : player.voices)
			voice.instrument.reset();
		player.reverb.reset();
		player.chorus.reset();
		player.tailRemaining = 0;
		player.draining = false;
		player.framePosition = std::min(frame, player.arrangement->durationFrames);
		if (player.arrangement->rendered)
			return;

		const auto& notes{ player.arrangement->notes };
		const auto firstPending{ std::lower_bound(notes.begin(), notes.end(), player.framePosition,
			[](const PreparedArrangementNote& note, std::uint64_t position)
			{
				return note.startFrame < position;
			}) };
		player.nextNote = static_cast<std::size_t>(std::distance(notes.begin(), firstPending));

		for (auto it{ notes.begin() }; it != firstPending; ++it)
		{
			const auto& instrument{ player.arrangement->instruments[it->instrument] };
			const auto tailFrames{ frames_for(std::visit(
				[](const auto& definition) { return definition.envelope.release; }, instrument.definition)) };
			if (player.framePosition >= it->noteOffFrame + tailFrames)
				continue;

			auto* const voice{ start_arrangement_note(player, *it) };
			if (voice == nullptr)
				continue;

			const auto age{ player.framePosition - it->startFrame };
			const auto heldFrames{ std::min(age, it->noteOffFrame - it->startFrame) };
			std::visit([heldFrames](auto& activeVoice) { activeVoice.advance(heldFrames); }, *voice->instrument);
			if (age >= it->noteOffFrame - it->startFrame)
			{
				std::visit([](auto& activeVoice) { activeVoice.note_off(); }, *voice->instrument);
				voice->noteOffSent = true;
				std::visit([age, heldFrames](auto& activeVoice)
				{
					activeVoice.advance(age - heldFrames);
				}, *voice->instrument);
			}
			if (std::visit([](const auto& activeVoice) { return activeVoice.finished(); }, *voice->instrument))
				voice->instrument.reset();
		}
	}

	void mix_arrangements(float* out, std::uint32_t frames) noexcept
	{
		const auto musicGain{ bus_gain(Bus::Music) };
		for (auto& player : arrangementPlayers)
		{
			if (!player.active || player.paused || !player.arrangement)
				continue;
			if (player.arrangement->rendered)
				mix_rendered_arrangement(player, out, frames, musicGain);
			else
				mix_arrangement_player(player, out, frames, musicGain);
		}
	}

	static void mix_rendered_arrangement(ArrangementPlayback& player, float* out, std::uint32_t frames,
		float musicGain) noexcept
	{
		const auto& rendered{ *player.arrangement->rendered };
		const auto total{ rendered.frame_count() };
		const auto scale{ rendered.scale / 32767.0f };
		for (std::uint32_t f{}; f < frames; ++f)
		{
			if (player.framePosition >= total)
			{
				player.active = false;
				break;
			}
			const auto gain{ player.gain.tick() * musicGain * scale };
			const auto index{ static_cast<std::size_t>(player.framePosition) * 2 };
			out[f * 2] += static_cast<float>(rendered.samples[index]) * gain;
			out[f * 2 + 1] += static_cast<float>(rendered.samples[index + 1]) * gain;
			++player.framePosition;
			if (player.stopping && player.gain.remaining == 0 && player.gain.value <= 0.0f)
			{
				player.active = false;
				break;
			}
		}
	}

	// Synthesizes `frames` of a live arrangement player into `out`. Reads no shared state apart from the sample
	// rate, so offline renders can call it from any thread.
	void mix_arrangement_player(ArrangementPlayback& player, float* out, std::uint32_t frames,
		float musicGain) const noexcept
	{
		for (std::uint32_t f{}; f < frames; ++f)
		{
			for (auto& voice : player.voices)
			{
				if (!voice.instrument)
					continue;
				if (!voice.noteOffSent && player.framePosition >= voice.noteOffFrame)
				{
					std::visit([](auto& instrument) { instrument.note_off(); }, *voice.instrument);
					voice.noteOffSent = true;
				}
				if (std::visit([](const auto& instrument) { return instrument.finished(); }, *voice.instrument))
					voice.instrument.reset();
			}

			while (!player.draining && player.framePosition < player.arrangement->durationFrames
				&& player.nextNote < player.arrangement->notes.size()
				&& player.arrangement->notes[player.nextNote].startFrame <= player.framePosition)
			{
				start_arrangement_note(player, player.arrangement->notes[player.nextNote]);
				++player.nextNote;
			}

			const auto frameGain{ player.gain.tick() * musicGain };
			float inputLeft{};
			float inputRight{};
			float chorusLeft{};
			float chorusRight{};
			float bypassLeft{};
			float bypassRight{};
			for (auto& voice : player.voices)
			{
				if (!voice.instrument)
					continue;

				float leftSample{};
				float rightSample{};
				const auto playing{ std::visit([&](auto& instrument)
				{
					using Instrument = std::decay_t<decltype(instrument)>;
					if constexpr (s_mono_instrument<Instrument>)
					{
						float sample{};
						if (!instrument.next(sample))
							return false;
						leftSample = sample;
						rightSample = sample;
						return true;
					}
					else
						return instrument.next(leftSample, rightSample);
				}, *voice.instrument) };
				if (!playing)
				{
					voice.instrument.reset();
					continue;
				}

				const auto left{ leftSample * frameGain * voice.leftPan };
				const auto right{ rightSample * frameGain * voice.rightPan };
				const auto dryLeft{ left * (1.0f - voice.chorusBlend) };
				const auto dryRight{ right * (1.0f - voice.chorusBlend) };
				inputLeft += dryLeft * voice.reverbSend;
				inputRight += dryRight * voice.reverbSend;
				bypassLeft += dryLeft * (1.0f - voice.reverbSend);
				bypassRight += dryRight * (1.0f - voice.reverbSend);
				chorusLeft += left * voice.chorusBlend * voice.reverbSend;
				chorusRight += right * voice.chorusBlend * voice.reverbSend;
				bypassLeft += left * voice.chorusBlend * (1.0f - voice.reverbSend);
				bypassRight += right * voice.chorusBlend * (1.0f - voice.reverbSend);
			}

			if (player.chorus.enabled())
			{
				float wetLeft{};
				float wetRight{};
				player.chorus.process(chorusLeft, chorusRight, wetLeft, wetRight);
				inputLeft += wetLeft;
				inputRight += wetRight;
			}

			float outputLeft{};
			float outputRight{};
			player.reverb.process(inputLeft, inputRight, outputLeft, outputRight);
			outputLeft += bypassLeft;
			outputRight += bypassRight;
			if (player.draining)
			{
				const auto tailGain{ player.tailGain.tick() };
				outputLeft *= tailGain;
				outputRight *= tailGain;
			}
			out[f * 2] += outputLeft;
			out[f * 2 + 1] += outputRight;

			if (player.stopping && !player.draining
				&& player.gain.remaining == 0 && player.gain.value <= 0.0f)
			{
				for (auto& voice : player.voices)
					voice.instrument.reset();
				player.draining = true;
				player.tailRemaining = player.reverb.tail_frames();
				player.tailGain.set(1.0f, 0);
			}
			if (player.framePosition >= player.arrangement->durationFrames)
			{
				for (auto& voice : player.voices)
				{
					if (voice.instrument && !voice.noteOffSent)
					{
						std::visit([](auto& instrument) { instrument.note_off(); }, *voice.instrument);
						voice.noteOffSent = true;
					}
				}
				if (std::ranges::none_of(player.voices, [](const ArrangementVoice& voice)
					{ return voice.instrument.has_value(); }) && !player.draining)
				{
					player.draining = true;
					player.tailRemaining = player.reverb.tail_frames();
					player.tailGain.set(1.0f, 0);
				}
			}
			if (player.draining)
			{
				if (player.tailRemaining > 0)
					--player.tailRemaining;
				if (player.tailRemaining == 0
					|| (player.stopping && player.tailGain.remaining == 0 && player.tailGain.value <= 0.0f))
				{
					player.active = false;
					break;
				}
			}
			else if (player.framePosition < player.arrangement->durationFrames)
				++player.framePosition;
		}
	}

	std::optional<RenderedArrangement> render_offline(const PreparedArrangement& arrangement,
		const std::atomic<bool>* cancelled) const
	{
		auto player{ std::make_unique<ArrangementPlayback>() };
		player->arrangement = std::shared_ptr<const PreparedArrangement>{ &arrangement, [](const PreparedArrangement*) {} };
		player->reverb.configure(arrangement.reverb, sampleRate);
		if (std::ranges::any_of(arrangement.instruments, [](const ArrangementInstrument& instrument)
			{ return instrument.chorusSend > 0.0f; }))
			player->chorus.configure(sampleRate);
		player->active = true;
		player->gain.set(1.0f, 0);

		const auto limit{ arrangement.durationFrames + player->reverb.tail_frames()
			+ static_cast<std::uint64_t>(sampleRate) * 60 };
		std::vector<float> mixed{};
		mixed.reserve(static_cast<std::size_t>(arrangement.durationFrames + player->reverb.tail_frames()) * 2);
		std::array<float, 2048> chunk{};
		while (player->active && mixed.size() / 2 < limit)
		{
			if (cancelled && cancelled->load(std::memory_order_relaxed))
				return std::nullopt;
			chunk.fill(0.0f);
			mix_arrangement_player(*player, chunk.data(), static_cast<std::uint32_t>(chunk.size() / 2), 1.0f);
			mixed.insert(mixed.end(), chunk.begin(), chunk.end());
		}
		// The last chunk is padded with silence after the tail ends.
		while (mixed.size() >= 2 && mixed.back() == 0.0f && mixed[mixed.size() - 2] == 0.0f)
			mixed.resize(mixed.size() - 2);

		float peak{};
		for (const auto value : mixed)
			peak = std::max(peak, std::abs(value));
		RenderedArrangement rendered{};
		rendered.sampleRate = sampleRate;
		rendered.scale = std::max(1.0f, peak);
		rendered.samples.resize(mixed.size());
		const auto toInteger{ 32767.0f / rendered.scale };
		for (std::size_t i{}; i < mixed.size(); ++i)
			rendered.samples[i] = static_cast<std::int16_t>(std::lrint(std::clamp(mixed[i] * toInteger, -32767.0f, 32767.0f)));
		return rendered;
	}

	void mix(float* output, std::uint32_t frames) noexcept
	{
		std::fill_n(output, static_cast<std::size_t>(frames) * 2, 0.0f);

		std::lock_guard lock{ mutex };
		std::uint32_t done{};
		while (done < frames)
		{
			const auto count{ std::min(s_chunk_frames, frames - done) };
			auto* const out{ output + static_cast<std::size_t>(done) * 2 };

			// Bus volumes glide to avoid zipper noise when a slider is dragged.
			const auto maxStep{ static_cast<float>(count) / (s_bus_ramp_seconds * static_cast<float>(sampleRate)) };
			for (std::size_t b{}; b < busGains.size(); ++b)
				busGains[b] += std::clamp(busTargets[b] - busGains[b], -maxStep, maxStep);

			mix_voices(out, count);
			mix_music(out, count);
			mix_streams(out, count);
			mix_arrangements(out, count);
			for (std::uint32_t i{}; i < count * 2; ++i)
				out[i] = soft_clip(out[i]);
			done += count;
		}
	}
};

std::optional<ax::audio::Bus> ax::audio::register_bus(std::string_view name)
{
	if (name.empty())
		return std::nullopt;
	auto& registry{ bus_registry() };
	std::lock_guard lock{ registry.mutex };
	const auto count{ registry.count.load() };
	for (std::size_t i{}; i < count; ++i)
		if (registry.names[i] == name)
			return static_cast<Bus>(i);
	if (count >= max_buses)
	{
		spdlog::error("<Audio> Can't add bus '{}': all {} are taken", name, max_buses);
		return std::nullopt;
	}
	registry.names[count] = std::string{ name };
	registry.count.store(count + 1);
	return static_cast<Bus>(count);
}

std::size_t ax::audio::bus_count() noexcept
{
	return bus_registry().count.load();
}

std::string_view ax::audio::bus_name(Bus bus) noexcept
{
	const auto index{ static_cast<std::size_t>(bus) };
	auto& registry{ bus_registry() };
	return index < registry.count.load() ? std::string_view{ registry.names[index] } : std::string_view{};
}

std::optional<ax::audio::Bus> ax::audio::bus_from_name(std::string_view name) noexcept
{
	auto& registry{ bus_registry() };
	const auto count{ registry.count.load() };
	for (std::size_t i{}; i < count; ++i)
		if (registry.names[i] == name)
			return static_cast<Bus>(i);
	return std::nullopt;
}

ax::audio::AudioSystem::Config ax::audio::AudioSystem::default_config()
{
	Config config{};
	config.seed = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
	return config;
}

ax::audio::AudioSystem::AudioSystem(const Config& config)
	: m_impl{ std::make_unique<Impl>(config) }
{
}

ax::audio::AudioSystem::~AudioSystem() = default;

bool ax::audio::AudioSystem::device_open() const noexcept
{
	return m_impl->deviceOpen;
}

bool ax::audio::AudioSystem::null_backend() const noexcept
{
	return m_impl->nullBackend;
}

std::uint32_t ax::audio::AudioSystem::sample_rate() const noexcept
{
	return m_impl->sampleRate;
}

bool ax::audio::AudioSystem::define_sound(const std::string& name, const SoundDefinition& definition, bool live)
{
	if (name.empty())
		return false;

	auto def{ definition };
	clamp_params(def.params);
	if (def.fm)
		clamp_fm_sfx(*def.fm);
	def.variants = std::clamp<std::uint32_t>(def.variants, 1, s_max_variants);
	def.mutation = sanitise(def.mutation, 0.0f, 1.0f, 0.0f);
	def.pitchVariation = sanitise(def.pitchVariation, 0.0f, 24.0f, 0.0f);
	def.volume = sanitise(def.volume, 0.0f, 4.0f, 1.0f);
	def.volumeVariation = sanitise(def.volumeVariation, 0.0f, 1.0f, 0.0f);
	def.maxInstances = std::max<std::uint32_t>(def.maxInstances, 1);
	def.cooldown = sanitise(def.cooldown, 0.0f, 60.0f, 0.0f);
	if (!valid_bus(def.bus))
		def.bus = Bus::Sfx;

	auto [it, inserted]{ m_impl->sounds.try_emplace(name) };
	auto& entry{ it->second };
	if (inserted)
		entry.id = m_impl->nextSoundId++;
	entry.definition = def;
	entry.variants.assign(def.variants, nullptr);
	entry.lastVariant = ~0u;
	entry.stereo = false;

	if (live && !inserted)
	{
		// Playing loops switch to the new sound where they are, with a short crossfade. One-shots finish
		// as they were.
		const auto buffer{ m_impl->render_variant(entry, 0) };
		std::lock_guard lock{ m_impl->mutex };
		for (auto& voice : m_impl->voices)
		{
			if (voice.stopping || voice.soundId != entry.id)
				continue;
			if (voice.loop && def.loop && !buffer->empty())
			{
				voice.fadeFrom = std::move(voice.buffer);
				voice.fadeStereo = voice.stereo;
				voice.fadePosition = voice.position;
				voice.fadeLength = std::max<std::uint32_t>(m_impl->frames_for(s_live_fade), 1);
				voice.fadeRemaining = voice.fadeLength;
				voice.buffer = buffer;
				voice.stereo = entry.stereo;
				const auto newFrames{ entry.stereo ? buffer->size() / 2 : buffer->size() };
				voice.position = std::fmod(voice.position, static_cast<double>(newFrames));
			}
			else
			{
				voice.loop = false;
			}
			voice.level = def.volume * voice.variation;
			voice.gain.set(voice.level * voice.volume, m_impl->frames_for(s_live_fade));
			voice.bus = def.bus;
		}
	}
	return true;
}

bool ax::audio::AudioSystem::has_sound(const std::string& name) const
{
	return m_impl->sounds.contains(name);
}

const ax::audio::SoundDefinition* ax::audio::AudioSystem::sound_definition(const std::string& name) const
{
	const auto it{ m_impl->sounds.find(name) };
	return it != m_impl->sounds.end() ? &it->second.definition : nullptr;
}

std::optional<ax::audio::SoundInfo> ax::audio::AudioSystem::sound_info(const std::string& name) const
{
	const auto it{ m_impl->sounds.find(name) };
	if (it == m_impl->sounds.end())
		return std::nullopt;

	auto& entry{ it->second };
	const auto first{ m_impl->render_variant(entry, 0) };
	SoundInfo info{};
	info.variants = static_cast<std::uint32_t>(entry.variants.size());
	info.renderedVariants = static_cast<std::uint32_t>(std::ranges::count_if(entry.variants, [](const auto& v) { return v != nullptr; }));
	const auto infoFrames{ entry.stereo ? first->size() / 2 : first->size() };
	info.length = static_cast<float>(infoFrames) / static_cast<float>(sfx_sample_rate);
	double sumSquares{};
	for (const auto sample : *first)
	{
		info.peak = std::max(info.peak, std::abs(sample));
		sumSquares += static_cast<double>(sample) * sample;
	}
	if (!first->empty())
		info.rms = static_cast<float>(std::sqrt(sumSquares / static_cast<double>(first->size())));
	info.loop = entry.definition.loop;
	if (info.loop)
		info.seam = loop_seam(*first);
	info.fm = entry.definition.fm.has_value();
	info.generated = entry.definition.generator != nullptr;
	info.bus = entry.definition.bus;
	return info;
}

std::vector<std::string> ax::audio::AudioSystem::sound_names() const
{
	std::vector<std::string> names{};
	names.reserve(m_impl->sounds.size());
	for (const auto& [name, _] : m_impl->sounds)
		names.push_back(name);
	return names;
}

bool ax::audio::AudioSystem::prepare_sound(const std::string& name)
{
	const auto it{ m_impl->sounds.find(name) };
	if (it == m_impl->sounds.end())
		return false;
	for (std::uint32_t i{}; i < it->second.variants.size(); ++i)
		m_impl->render_variant(it->second, i);
	return true;
}

namespace
{
	void hash_envelope(ax::ContentHash& hash, const ax::audio::FmEnvelope& envelope)
	{
		for (const auto rate : envelope.rates) hash.add(rate);
		for (const auto level : envelope.levels) hash.add(level);
	}

	void hash_instrument_envelope(ax::ContentHash& hash, const ax::audio::InstrumentEnvelope& envelope)
	{
		hash.add(envelope.attack).add(envelope.decay).add(envelope.sustain).add(envelope.release);
	}

	void hash_fm_patch(ax::ContentHash& hash, const ax::audio::FmInstrumentDefinition& patch)
	{
		for (const auto& op : patch.operators)
		{
			hash_envelope(hash, op.envelope);
			hash.add(op.outputLevel).add(op.fixedFrequency).add(op.coarse).add(op.fine).add(op.detune)
				.add(op.velocitySensitivity).add(op.ampModSensitivity).add(op.rateScaling)
				.add(op.levelScalingBreakpoint).add(op.levelScalingLeftDepth).add(op.levelScalingRightDepth)
				.add(op.levelScalingLeftCurve).add(op.levelScalingRightCurve);
		}
		hash.add(patch.algorithm).add(patch.feedback).add(patch.transpose);
		hash_envelope(hash, patch.pitchEnvelope);
		hash.add(patch.lfo.wave).add(patch.lfo.speed).add(patch.lfo.delay).add(patch.lfo.pitchModDepth)
			.add(patch.lfo.ampModDepth).add(patch.lfo.pitchModSensitivity);
		hash.add(patch.envelope.attack).add(patch.envelope.decay).add(patch.envelope.sustain).add(patch.envelope.release);
		hash.add(patch.gain).add(patch.outputTrim);
	}

	void hash_sound_definition(ax::ContentHash& hash, const ax::audio::SoundDefinition& def)
	{
		hash.add(def.seed).add(def.mutation).add(def.variants).add(def.loop).add(def.fm.has_value());
		if (def.fm)
		{
			const auto& fm{ *def.fm };
			hash_fm_patch(hash, fm.patch);
			hash.add(fm.note).add(fm.velocity).add(fm.hold).add(fm.loopLength);
			return;
		}
		hash.add(def.generator != nullptr);
		if (def.generator)
		{
			def.generator->hash(hash);
			return;
		}
		const auto& p{ def.params };
		hash.add(p.waveType).add(p.attack).add(p.sustain).add(p.punch).add(p.decay)
			.add(p.baseFreq).add(p.freqLimit).add(p.freqSlide).add(p.freqDeltaSlide).add(p.vibratoDepth).add(p.vibratoSpeed)
			.add(p.arpMod).add(p.arpSpeed).add(p.duty).add(p.dutySweep).add(p.repeatSpeed)
			.add(p.phaserOffset).add(p.phaserSweep).add(p.lpfFreq).add(p.lpfSweep).add(p.lpfResonance)
			.add(p.hpfFreq).add(p.hpfSweep).add(p.volume);
	}
}

std::uint64_t ax::audio::AudioSystem::arrangement_render_key(const PreparedArrangement& arrangement) const
{
	ContentHash hash{};
	hash.add("arrangement").add(s_arrangement_render_version).add(m_impl->sampleRate).add(arrangement.sampleRate)
		.add(arrangement.tempo).add(arrangement.durationFrames)
		.add(arrangement.reverb.wet).add(arrangement.reverb.decaySeconds).add(arrangement.reverb.damping);
	hash.add(static_cast<std::uint64_t>(arrangement.instruments.size()));
	for (const auto& instrument : arrangement.instruments)
	{
		hash.add(instrument.chorusSend).add(instrument.reverbSend)
			.add(static_cast<std::uint64_t>(instrument.definition.index()));
		std::visit([&hash](const auto& definition)
		{
			using Definition = std::decay_t<decltype(definition)>;
			if constexpr (std::is_same_v<Definition, SynthInstrumentDefinition>)
			{
				hash.add(definition.wave);
				hash_instrument_envelope(hash, definition.envelope);
				hash.add(definition.gain).add(definition.detuneCents).add(definition.vibratoCents)
					.add(definition.vibratoRate).add(definition.lowPassHz).add(definition.pitchDropSemitones)
					.add(definition.pitchDropSeconds);
			}
			else if constexpr (std::is_same_v<Definition, SamplerInstrumentDefinition>)
			{
				hash.add(definition.rootNote).add(definition.tuningCents).add(definition.startFrame)
					.add(definition.endFrame).add(definition.loopStartFrame).add(definition.loopEndFrame);
				hash_instrument_envelope(hash, definition.envelope);
				hash.add(definition.gain).add(definition.loop);
			}
			else
				hash_fm_patch(hash, definition);
		}, instrument.definition);
		hash.add(instrument.sample != nullptr);
		if (instrument.sample)
		{
			hash.add(instrument.sample->sampleRate).add(instrument.sample->channels);
			hash.add_span(std::span<const float>{ instrument.sample->samples });
		}
	}
	hash.add(static_cast<std::uint64_t>(arrangement.notes.size()));
	for (const auto& note : arrangement.notes)
		hash.add(note.startFrame).add(note.noteOffFrame).add(note.instrument).add(note.note).add(note.velocity).add(note.pan);
	return hash.value();
}

std::optional<std::uint64_t> ax::audio::AudioSystem::sound_render_key(const std::string& name) const
{
	const auto it{ m_impl->sounds.find(name) };
	if (it == m_impl->sounds.end())
		return std::nullopt;
	ContentHash hash{};
	hash.add("sound").add(s_sound_render_version).add(sfx_sample_rate);
	hash_sound_definition(hash, it->second.definition);
	return hash.value();
}

std::vector<std::shared_ptr<const std::vector<float>>> ax::audio::AudioSystem::sound_variants(const std::string& name)
{
	const auto it{ m_impl->sounds.find(name) };
	if (it == m_impl->sounds.end())
		return {};
	for (std::uint32_t i{}; i < it->second.variants.size(); ++i)
		m_impl->render_variant(it->second, i);
	return it->second.variants;
}

bool ax::audio::AudioSystem::set_sound_variants(const std::string& name, std::vector<std::vector<float>> variants)
{
	const auto it{ m_impl->sounds.find(name) };
	if (it == m_impl->sounds.end() || variants.size() != it->second.variants.size())
		return false;
	for (std::size_t i{}; i < variants.size(); ++i)
		it->second.variants[i] = std::make_shared<const std::vector<float>>(std::move(variants[i]));
	it->second.stereo = false;
	return true;
}

bool ax::audio::AudioSystem::set_sound_variants_stereo(const std::string& name, std::vector<std::vector<float>> variants)
{
	const auto it{ m_impl->sounds.find(name) };
	if (it == m_impl->sounds.end() || variants.size() != it->second.variants.size())
		return false;
	for (const auto& variant : variants)
	{
		if (variant.empty() || (variant.size() % 2) != 0)
			return false;
	}
	for (std::size_t i{}; i < variants.size(); ++i)
		it->second.variants[i] = std::make_shared<const std::vector<float>>(std::move(variants[i]));
	it->second.stereo = true;
	return true;
}

std::vector<std::pair<float, float>> ax::audio::AudioSystem::sound_waveform(const std::string& name, std::uint32_t buckets)
{
	const auto it{ m_impl->sounds.find(name) };
	if (it == m_impl->sounds.end() || buckets == 0)
		return {};

	const auto samples{ m_impl->render_variant(it->second, 0) };
	buckets = std::min<std::uint32_t>(buckets, 4096);
	std::vector<std::pair<float, float>> result(buckets, { 0.0f, 0.0f });
	const auto size{ samples->size() };
	if (size == 0)
		return result;
	for (std::uint32_t b{}; b < buckets; ++b)
	{
		const auto begin{ static_cast<std::size_t>(static_cast<std::uint64_t>(b) * size / buckets) };
		const auto end{ std::max(begin + 1, static_cast<std::size_t>(static_cast<std::uint64_t>(b + 1) * size / buckets)) };
		auto lo{ 0.0f };
		auto hi{ 0.0f };
		for (auto i{ begin }; i < end && i < size; ++i)
		{
			lo = std::min(lo, (*samples)[i]);
			hi = std::max(hi, (*samples)[i]);
		}
		result[b] = { lo, hi };
	}
	return result;
}

ax::audio::VoiceId ax::audio::AudioSystem::play(const std::string& name, const PlayOptions& options)
{
	m_impl->pump();
	auto& impl{ *m_impl };
	const auto it{ impl.sounds.find(name) };
	if (it == impl.sounds.end())
		return 0;

	auto& entry{ it->second };
	const auto& def{ entry.definition };
	const auto now{ std::chrono::steady_clock::now() };
	if (entry.played && def.cooldown > 0.0f && std::chrono::duration<float>(now - entry.lastPlay).count() < def.cooldown)
		return 0;

	auto variant{ 0u };
	const auto variantCount{ static_cast<std::uint32_t>(entry.variants.size()) };
	if (variantCount > 1)
	{
		std::uniform_int_distribution<std::uint32_t> dist{ 0, variantCount - 1 };
		variant = dist(impl.rng);
		if (variant == entry.lastVariant)
			variant = (variant + 1 + dist(impl.rng) % (variantCount - 1)) % variantCount;
	}
	auto buffer{ impl.render_variant(entry, variant) };
	if (buffer->empty())
		return 0;

	entry.lastVariant = variant;
	entry.lastPlay = now;
	entry.played = true;

	std::uniform_real_distribution<float> unit{ -1.0f, 1.0f };
	const auto semitones{ def.pitchVariation * unit(impl.rng) };
	const auto pitchVariation{ std::exp2(semitones / 12.0f) };
	const auto pitch{ sanitise(options.pitch, 0.01f, 16.0f, 1.0f) * pitchVariation };
	const auto variation{ 1.0f + def.volumeVariation * unit(impl.rng) };
	const auto playVolume{ sanitise(options.volume, 0.0f, 4.0f, 1.0f) };
	const auto volume{ def.volume * variation * playVolume };

	std::lock_guard lock{ impl.mutex };

	// Enforce the per-sound and global voice limits by fading out the oldest voices.
	std::size_t instances{};
	for (const auto& voice : impl.voices)
	{
		if (voice.stopping)
			continue;
		if (voice.soundId == entry.id)
			++instances;
	}
	for (auto& voice : impl.voices)
	{
		if (instances < def.maxInstances)
			break;
		if (!voice.stopping && voice.soundId == entry.id)
		{
			impl.stop_voice(voice, s_steal_fade);
			--instances;
		}
	}
	impl.make_voice_room();

	Voice voice{};
	voice.id = impl.nextVoiceId++;
	voice.soundId = entry.id;
	voice.buffer = std::move(buffer);
	voice.pitch = pitch;
	voice.pitchVariation = pitchVariation;
	voice.variation = variation;
	voice.level = def.volume * variation;
	voice.volume = playVolume;
	voice.loop = options.loop.value_or(def.loop);
	voice.stereo = entry.stereo;
	voice.bus = def.bus;
	voice.pan.set(sanitise(options.pan, -1.0f, 1.0f, 0.0f), 0);
	if (options.fadeIn > 0.0f)
		voice.gain.set(volume, impl.frames_for(options.fadeIn));
	else
		voice.gain.set(volume, 0);
	impl.voices.push_back(std::move(voice));
	return impl.voices.back().id;
}

ax::audio::VoiceId ax::audio::AudioSystem::play_buffer(std::shared_ptr<const std::vector<float>> samples, Bus bus,
	const PlayOptions& options)
{
	m_impl->pump();
	if (!samples || samples->empty() || !valid_bus(bus))
		return 0;
	auto& impl{ *m_impl };
	const auto volume{ sanitise(options.volume, 0.0f, 4.0f, 1.0f) };

	std::lock_guard lock{ impl.mutex };
	impl.make_voice_room();
	Voice voice{};
	voice.id = impl.nextVoiceId++;
	voice.buffer = std::move(samples);
	voice.pitch = sanitise(options.pitch, 0.01f, 16.0f, 1.0f);
	voice.volume = volume;
	voice.loop = options.loop.value_or(false);
	voice.bus = bus;
	voice.pan.set(sanitise(options.pan, -1.0f, 1.0f, 0.0f), 0);
	voice.gain.set(volume, options.fadeIn > 0.0f ? impl.frames_for(options.fadeIn) : 0);
	impl.voices.push_back(std::move(voice));
	return impl.voices.back().id;
}

ax::audio::VoiceId ax::audio::AudioSystem::play_synth(const SynthInstrumentDefinition& definition,
	std::uint8_t note, float velocity, const InstrumentPlayOptions& options)
{
	m_impl->pump();
	if (!valid_bus(options.bus))
		return 0;

	Voice voice{};
	voice.instrument.emplace(std::in_place_type<SynthInstrumentVoice>, definition, note, velocity, m_impl->sampleRate);
	if (!std::get<SynthInstrumentVoice>(*voice.instrument).valid())
		return 0;

	voice.bus = options.bus;
	voice.pan.set(sanitise(options.pan, -1.0f, 1.0f, 0.0f), 0);
	voice.gain.set(sanitise(options.volume, 0.0f, 4.0f, 1.0f), 0);

	std::lock_guard lock{ m_impl->mutex };
	m_impl->make_voice_room();
	voice.id = m_impl->nextVoiceId++;
	m_impl->voices.push_back(std::move(voice));
	return m_impl->voices.back().id;
}

ax::audio::VoiceId ax::audio::AudioSystem::play_fm(const FmInstrumentDefinition& definition,
	std::uint8_t note, float velocity, const InstrumentPlayOptions& options)
{
	m_impl->pump();
	if (!valid_bus(options.bus))
		return 0;

	Voice voice{};
	voice.instrument.emplace(std::in_place_type<FmInstrumentVoice>, definition, note, velocity, m_impl->sampleRate);
	if (!std::get<FmInstrumentVoice>(*voice.instrument).valid())
		return 0;

	voice.bus = options.bus;
	voice.pan.set(sanitise(options.pan, -1.0f, 1.0f, 0.0f), 0);
	voice.gain.set(sanitise(options.volume, 0.0f, 4.0f, 1.0f), 0);

	std::lock_guard lock{ m_impl->mutex };
	m_impl->make_voice_room();
	voice.id = m_impl->nextVoiceId++;
	m_impl->voices.push_back(std::move(voice));
	return m_impl->voices.back().id;
}

ax::audio::VoiceId ax::audio::AudioSystem::play_sampler(const AudioSampleData& sample,
	const SamplerInstrumentDefinition& definition, std::uint8_t note, float velocity,
	const InstrumentPlayOptions& options)
{
	m_impl->pump();
	if (!valid_bus(options.bus))
		return 0;

	Voice voice{};
	voice.instrument.emplace(std::in_place_type<SamplerInstrumentVoice>, sample, definition, note,
		velocity, m_impl->sampleRate);
	if (!std::get<SamplerInstrumentVoice>(*voice.instrument).valid())
		return 0;

	voice.loop = definition.loop;
	voice.bus = options.bus;
	voice.pan.set(sanitise(options.pan, -1.0f, 1.0f, 0.0f), 0);
	voice.gain.set(sanitise(options.volume, 0.0f, 4.0f, 1.0f), 0);

	std::lock_guard lock{ m_impl->mutex };
	m_impl->make_voice_room();
	voice.id = m_impl->nextVoiceId++;
	m_impl->voices.push_back(std::move(voice));
	return m_impl->voices.back().id;
}

bool ax::audio::AudioSystem::note_off(VoiceId id)
{
	m_impl->pump();
	std::lock_guard lock{ m_impl->mutex };
	auto* voice{ m_impl->find_voice(id) };
	if (voice == nullptr || !voice->instrument || voice->stopping)
		return false;

	std::visit([](auto& instrument) { instrument.note_off(); }, *voice->instrument);
	return true;
}

bool ax::audio::AudioSystem::update_voice(VoiceId id, const VoiceUpdate& update)
{
	m_impl->pump();
	std::lock_guard lock{ m_impl->mutex };
	auto* voice{ m_impl->find_voice(id) };
	if (voice == nullptr || voice->stopping)
		return false;
	if (voice->instrument && update.pitch)
		return false;

	const auto frames{ m_impl->frames_for(update.ramp) };
	// Volume and pitch mean the same as in play(): they scale the sound's own (varied) level and pitch.
	if (update.volume)
	{
		voice->volume = sanitise(*update.volume, 0.0f, 4.0f, voice->volume);
		voice->gain.set(voice->level * voice->volume, frames);
	}
	if (update.pan)
		voice->pan.set(sanitise(*update.pan, -1.0f, 1.0f, voice->pan.target), frames);
	if (update.pitch)
		voice->pitch = voice->pitchVariation * sanitise(*update.pitch, 0.01f, 16.0f, 1.0f);
	return true;
}

void ax::audio::AudioSystem::stop(VoiceId id, float fade)
{
	m_impl->pump();
	std::lock_guard lock{ m_impl->mutex };
	if (auto* voice{ m_impl->find_voice(id) }; voice != nullptr && !voice->stopping)
		m_impl->stop_voice(*voice, fade);
}

void ax::audio::AudioSystem::stop_sound(const std::string& name, float fade)
{
	m_impl->pump();
	const auto it{ m_impl->sounds.find(name) };
	if (it == m_impl->sounds.end())
		return;

	std::lock_guard lock{ m_impl->mutex };
	for (auto& voice : m_impl->voices)
	{
		if (!voice.stopping && voice.soundId == it->second.id)
			m_impl->stop_voice(voice, fade);
	}
}

void ax::audio::AudioSystem::stop_all(float fade)
{
	m_impl->pump();
	std::lock_guard lock{ m_impl->mutex };
	for (auto& voice : m_impl->voices)
	{
		if (!voice.stopping)
			m_impl->stop_voice(voice, fade);
	}
}

bool ax::audio::AudioSystem::is_playing(VoiceId id) const
{
	m_impl->pump();
	std::lock_guard lock{ m_impl->mutex };
	const auto* voice{ m_impl->find_voice(id) };
	return voice != nullptr && !voice->stopping;
}

std::size_t ax::audio::AudioSystem::voice_count() const
{
	m_impl->pump();
	std::lock_guard lock{ m_impl->mutex };
	return static_cast<std::size_t>(std::ranges::count_if(m_impl->voices, [](const Voice& v) { return !v.stopping; }));
}

void ax::audio::AudioSystem::set_bus_volume(Bus bus, float volume)
{
	const auto index{ static_cast<std::size_t>(bus) };
	if (index >= m_impl->busTargets.size())
		return;
	std::lock_guard lock{ m_impl->mutex };
	m_impl->busTargets[index] = sanitise(volume, 0.0f, 4.0f, m_impl->busTargets[index]);
}

float ax::audio::AudioSystem::bus_volume(Bus bus) const
{
	const auto index{ static_cast<std::size_t>(bus) };
	if (index >= m_impl->busTargets.size())
		return 0.0f;
	std::lock_guard lock{ m_impl->mutex };
	return m_impl->busTargets[index];
}

bool ax::audio::AudioSystem::play_music(const Music& music, float fade)
{
	m_impl->pump();
	std::lock_guard lock{ m_impl->mutex };
	for (auto& player : m_impl->arrangementPlayers)
		m_impl->stop_arrangement_player(player, fade);
	m_impl->playlistActive = false;
	m_impl->playlist.clear();
	m_impl->waitingForGap = false;
	return m_impl->start_stream(music, fade);
}

bool ax::audio::AudioSystem::play_playlist(std::vector<const Music*> tracks, const PlaylistOptions& options)
{
	m_impl->pump();
	std::erase(tracks, nullptr);
	if (tracks.empty())
		return false;

	std::lock_guard lock{ m_impl->mutex };
	for (auto& player : m_impl->arrangementPlayers)
		m_impl->stop_arrangement_player(player, options.fade);
	m_impl->playlist = std::move(tracks);
	m_impl->playlistOptions = options;
	m_impl->playlistOptions.fade = sanitise(options.fade, 0.0f, 60.0f, 1.0f);
	m_impl->playlistOptions.gap = sanitise(options.gap, 0.0f, 600.0f, 2.0f);
	m_impl->playlistActive = true;
	m_impl->build_playlist_order();
	m_impl->advance_playlist(m_impl->playlistOptions.fade);
	return m_impl->playlistActive;
}

bool ax::audio::AudioSystem::next_track(float fade)
{
	m_impl->pump();
	std::lock_guard lock{ m_impl->mutex };
	if (!m_impl->playlistActive)
		return false;
	m_impl->advance_playlist(fade);
	return m_impl->playlistActive;
}

bool ax::audio::AudioSystem::previous_track(float fade)
{
	m_impl->pump();
	std::lock_guard lock{ m_impl->mutex };
	if (!m_impl->playlistActive || m_impl->playlist.empty() || m_impl->playlistPosition == 0)
		return false;
	if (m_impl->playlistPosition == 1)
	{
		if (!m_impl->playlistOptions.repeat)
			return false;
		m_impl->playlistPosition = m_impl->playlistOrder.size() - 1;
	}
	else
	{
		m_impl->playlistPosition -= 2;
	}
	m_impl->advance_playlist(fade);
	return m_impl->playlistActive;
}

void ax::audio::AudioSystem::stop_music(float fade)
{
	m_impl->pump();
	std::lock_guard lock{ m_impl->mutex };
	m_impl->playlistActive = false;
	m_impl->waitingForGap = false;
	for (auto& stream : m_impl->music)
	{
		stream->stopping = true;
		stream->gain.set(0.0f, std::max<std::uint32_t>(m_impl->frames_for(fade), 64));
	}
	for (auto& player : m_impl->arrangementPlayers)
		m_impl->stop_arrangement_player(player, fade);
}

void ax::audio::AudioSystem::set_music_paused(bool paused)
{
	std::lock_guard lock{ m_impl->mutex };
	m_impl->musicPaused = paused;
}

bool ax::audio::AudioSystem::music_paused() const
{
	std::lock_guard lock{ m_impl->mutex };
	return m_impl->musicPaused;
}

std::string ax::audio::AudioSystem::current_music() const
{
	m_impl->pump();
	std::lock_guard lock{ m_impl->mutex };
	for (auto it{ m_impl->music.rbegin() }; it != m_impl->music.rend(); ++it)
	{
		if (!(*it)->stopping && !(*it)->finished)
			return (*it)->music->asset_name();
	}
	return {};
}

bool ax::audio::AudioSystem::playlist_active() const
{
	m_impl->pump();
	std::lock_guard lock{ m_impl->mutex };
	return m_impl->playlistActive;
}

bool ax::audio::AudioSystem::play_stream(std::shared_ptr<AudioStream> stream, Bus bus, float fade)
{
	m_impl->pump();
	if (!stream || !valid_bus(bus))
		return false;
	StreamVoice voice{ .stream = std::move(stream), .bus = bus };
	voice.gain.value = fade > 0.0f ? 0.0f : 1.0f;
	voice.gain.set(1.0f, m_impl->frames_for(fade));
	std::lock_guard lock{ m_impl->mutex };
	std::erase_if(m_impl->streams, [](const StreamVoice& one) { return one.finished; });
	if (std::ranges::any_of(m_impl->streams, [&voice](const StreamVoice& one) { return one.stream == voice.stream; }))
		return false;
	m_impl->streams.push_back(std::move(voice));
	return true;
}

void ax::audio::AudioSystem::stop_stream(const std::shared_ptr<AudioStream>& stream, float fade)
{
	m_impl->pump();
	std::lock_guard lock{ m_impl->mutex };
	std::erase_if(m_impl->streams, [](const StreamVoice& one) { return one.finished; });
	for (auto& voice : m_impl->streams)
	{
		if (voice.stream != stream || voice.stopping)
			continue;
		voice.stopping = true;
		voice.gain.set(0.0f, std::max<std::uint32_t>(m_impl->frames_for(fade), 32));
	}
}

bool ax::audio::AudioSystem::define_arrangement(const std::string& name, Arrangement arrangement,
	std::string& error)
{
	if (name.empty())
	{
		error = "arrangement name must not be empty";
		spdlog::error("<Audio> Failed to define arrangement: {}", error);
		return false;
	}
	auto prepared{ prepare_arrangement(std::move(arrangement), m_impl->sampleRate, error) };
	if (!prepared)
	{
		spdlog::error("<Audio> Failed to prepare arrangement '{}': {}", name, error);
		return false;
	}
	m_impl->arrangements.insert_or_assign(name, std::move(prepared));
	return true;
}

std::vector<std::string> ax::audio::AudioSystem::arrangement_names() const
{
	std::vector<std::string> names{};
	names.reserve(m_impl->arrangements.size());
	for (const auto& [name, _] : m_impl->arrangements)
		names.push_back(name);
	return names;
}

std::shared_ptr<const ax::audio::PreparedArrangement> ax::audio::AudioSystem::arrangement(const std::string& name) const
{
	const auto it{ m_impl->arrangements.find(name) };
	return it != m_impl->arrangements.end() ? it->second : nullptr;
}

std::optional<ax::audio::RenderedArrangement> ax::audio::AudioSystem::render_arrangement(
	const PreparedArrangement& arrangement, const std::atomic<bool>* cancelled) const
{
	if (arrangement.sampleRate != m_impl->sampleRate)
	{
		spdlog::error("<Audio> Cannot render an arrangement prepared at {} Hz on a {} Hz device",
			arrangement.sampleRate, m_impl->sampleRate);
		return std::nullopt;
	}
	return m_impl->render_offline(arrangement, cancelled);
}

bool ax::audio::AudioSystem::set_arrangement_rendering(const std::string& name,
	std::shared_ptr<const RenderedArrangement> rendered)
{
	const auto it{ m_impl->arrangements.find(name) };
	if (it == m_impl->arrangements.end() || !rendered || rendered->sampleRate != it->second->sampleRate)
		return false;
	auto copy{ std::make_shared<PreparedArrangement>(*it->second) };
	copy->rendered = std::move(rendered);
	it->second = std::move(copy);
	return true;
}

bool ax::audio::AudioSystem::play_arrangement(const std::string& name, float fade)
{
	fade = sanitise(fade, 0.0f, 60.0f, 0.1f);
	m_impl->pump();
	const auto it{ m_impl->arrangements.find(name) };
	if (it == m_impl->arrangements.end())
	{
		spdlog::warn("<Audio> Unknown arrangement '{}'", name);
		return false;
	}
	StereoReverb reverb{};
	StereoChorus chorus{};
	if (!it->second->rendered)
	{
		reverb.configure(it->second->reverb, m_impl->sampleRate);
		if (std::ranges::any_of(it->second->instruments, [](const ArrangementInstrument& instrument)
			{ return instrument.chorusSend > 0.0f; }))
			chorus.configure(m_impl->sampleRate);
	}

	std::lock_guard lock{ m_impl->mutex };
	for (auto& stream : m_impl->music)
	{
		stream->stopping = true;
		stream->gain.set(0.0f, std::max<std::uint32_t>(m_impl->frames_for(fade), 64));
	}
	m_impl->playlistActive = false;
	m_impl->playlist.clear();
	m_impl->waitingForGap = false;

	const auto oldIndex{ m_impl->currentArrangement };
	for (std::size_t i{}; i < m_impl->arrangementPlayers.size(); ++i)
	{
		auto& player{ m_impl->arrangementPlayers[i] };
		if (player.active)
			m_impl->stop_arrangement_player(player, fade);
	}

	const auto targetIndex{ oldIndex < 0 ? 0 : 1 - oldIndex };
	auto& target{ m_impl->arrangementPlayers[static_cast<std::size_t>(targetIndex)] };
	target = ArrangementPlayback{};
	target.arrangement = it->second;
	target.name = name;
	target.reverb = std::move(reverb);
	target.chorus = std::move(chorus);
	target.active = true;
	target.gain.value = fade > 0.0f ? 0.0f : 1.0f;
	target.gain.set(1.0f, m_impl->frames_for(fade));
	m_impl->currentArrangement = targetIndex;
	return true;
}

void ax::audio::AudioSystem::stop_arrangement(float fade)
{
	fade = sanitise(fade, 0.0f, 60.0f, 0.1f);
	m_impl->pump();
	std::lock_guard lock{ m_impl->mutex };
	for (auto& player : m_impl->arrangementPlayers)
		m_impl->stop_arrangement_player(player, fade);
}

bool ax::audio::AudioSystem::seek_arrangement(float positionSeconds)
{
	m_impl->pump();
	if (!std::isfinite(positionSeconds))
		return false;

	std::lock_guard lock{ m_impl->mutex };
	if (m_impl->currentArrangement < 0)
		return false;
	auto& player{ m_impl->arrangementPlayers[static_cast<std::size_t>(m_impl->currentArrangement)] };
	if (!player.arrangement)
		return false;

	const auto maxSeconds{ static_cast<double>(player.arrangement->durationFrames)
		/ static_cast<double>(player.arrangement->sampleRate) };
	const auto clampedSeconds{ std::clamp(static_cast<double>(positionSeconds), 0.0, maxSeconds) };
	const auto targetFrame{ static_cast<std::uint64_t>(std::llround(
		clampedSeconds * static_cast<double>(player.arrangement->sampleRate))) };
	m_impl->position_arrangement_player(player, targetFrame);
	player.stopping = false;
	player.active = targetFrame < player.arrangement->durationFrames;
	player.gain.set(1.0f, m_impl->frames_for(0.01f));
	return true;
}

void ax::audio::AudioSystem::set_arrangement_paused(bool paused)
{
	std::lock_guard lock{ m_impl->mutex };
	if (m_impl->currentArrangement >= 0)
		m_impl->arrangementPlayers[static_cast<std::size_t>(m_impl->currentArrangement)].paused = paused;
}

ax::audio::ArrangementPlaybackInfo ax::audio::AudioSystem::arrangement_playback() const
{
	m_impl->pump();
	std::lock_guard lock{ m_impl->mutex };
	if (m_impl->currentArrangement < 0)
		return {};

	const auto& player{ m_impl->arrangementPlayers[static_cast<std::size_t>(m_impl->currentArrangement)] };
	if (!player.arrangement)
		return {};
	return ArrangementPlaybackInfo{
		.name = player.name,
		.active = player.active,
		.paused = player.paused,
		.positionSeconds = static_cast<float>(std::min(player.framePosition, player.arrangement->durationFrames))
			/ static_cast<float>(player.arrangement->sampleRate),
		.durationSeconds = static_cast<float>(player.arrangement->durationFrames)
			/ static_cast<float>(player.arrangement->sampleRate) };
}

void ax::audio::AudioSystem::mix(float* output, std::uint32_t frames) noexcept
{
	m_impl->mix(output, frames);
}
