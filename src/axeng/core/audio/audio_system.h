#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "axeng/core/audio/arrangement.h"
#include "axeng/core/audio/audio_stream.h"
#include "axeng/core/audio/instrument.h"
#include "axeng/core/audio/fm_sfx.h"
#include "axeng/core/audio/sound_generator.h"
#include "axeng/core/audio/sfx_synth.h"
#include "axeng/core/helpers.h"

namespace ax
{
	class Music;
}

namespace ax::audio
{
	// A mixer bus (channel): every voice plays on one, and its level is voice volume x bus x master. The engine's own are
	// named here; applications add more by name with register_bus (an "ambience" bus, say), up to max_buses in all.
	enum class Bus : std::uint8_t
	{
		Master,
		Sfx,
		Ui,
		Music,
	};
	inline constexpr std::size_t max_buses{ 64 };

	// Adds a bus by name, or finds the one already registered under it (for the whole process, so names mean the same
	// to every audio system). None for an empty name or once max_buses are taken. Thread safe.
	std::optional<Bus> register_bus(std::string_view name);
	// How many buses there are, built in and registered.
	std::size_t bus_count() noexcept;
	std::string_view bus_name(Bus bus) noexcept;
	std::optional<Bus> bus_from_name(std::string_view name) noexcept;

	// 0 is never a valid voice.
	using VoiceId = std::uint64_t;

	struct SoundDefinition
	{
		SfxParams params{};
		// When set, the sound is played on the FM voice instead of the sfxr-style synth, and `params` is unused.
		std::optional<FmSfxParams> fm{};
		// When set (and fm is not), the application renders the sound (see SoundGenerator) and `params` is unused.
		std::shared_ptr<const SoundGenerator> generator{};
		std::uint64_t seed{ 0 };
		// How far each variant's parameters may drift from `params` (see audio::mutate).
		float mutation{ 0.0f };
		// Number of pre-rendered variants to choose between. Variant 0 always uses `params` unchanged.
		std::uint32_t variants{ 1 };
		// Random playback pitch offset per play, in +/- semitones.
		float pitchVariation{ 0.0f };
		float volume{ 1.0f };
		// Random playback volume offset per play, as a +/- fraction of volume.
		float volumeVariation{ 0.0f };
		// When exceeded, the oldest instance of this sound is faded out.
		std::uint32_t maxInstances{ 8 };
		// Minimum seconds between plays of this sound. Plays during the cooldown are ignored.
		float cooldown{ 0.0f };
		bool loop{ false };
		Bus bus{ Bus::Sfx };
	};

	struct PlayOptions
	{
		float volume{ 1.0f };
		// Playback rate multiplier, applied on top of the definition's pitch variation.
		float pitch{ 1.0f };
		// -1 = left, 1 = right.
		float pan{ 0.0f };
		std::optional<bool> loop{};
		float fadeIn{ 0.0f };
	};

	struct InstrumentPlayOptions
	{
		float volume{ 1.0f };
		float pan{ 0.0f };
		Bus bus{ Bus::Music };
	};

	struct VoiceUpdate
	{
		std::optional<float> volume{};
		std::optional<float> pitch{};
		std::optional<float> pan{};
		// Seconds to glide to the new volume/pan.
		float ramp{ 0.05f };
	};

	struct SoundInfo
	{
		std::uint32_t variants{};
		std::uint32_t renderedVariants{};
		// Length of variant 0 in seconds.
		float length{};
		// Peak and RMS level of variant 0.
		float peak{};
		float rms{};
		// For loops, how audible the wrap is (see audio::loop_seam); 0 for one-shots.
		float seam{};
		bool loop{};
		bool fm{};
		// Rendered by a SoundGenerator.
		bool generated{};
		Bus bus{};
	};

	struct PlaylistOptions
	{
		bool shuffle{ true };
		// Start again (reshuffled) after the last track instead of stopping.
		bool repeat{ true };
		// Crossfade used when starting the playlist or skipping tracks.
		float fade{ 1.0f };
		// Silence between tracks that end naturally.
		float gap{ 2.0f };
	};

	struct ArrangementPlaybackInfo
	{
		std::string name{};
		bool active{};
		bool paused{};
		float positionSeconds{};
		float durationSeconds{};
	};

	class AudioSystem
	{
	public:
		DISABLE_COPY_AND_MOVE(AudioSystem);

		struct Config
		{
			// When false no output device is opened. Time still passes: API calls mix the elapsed time into a
			// discarded buffer, so sounds finish and playlists advance as if a device were playing them.
			bool openDevice{ true };
			// Only mix when mix() is called explicitly (used by tests to control time). Implies no device.
			bool manualMix{ false };
			// 0 uses the device's native rate (or 48000 without a device).
			std::uint32_t sampleRate{ 0 };
			// Uses miniaudio's null backend: a real audio thread that discards its output.
			bool nullBackend{ false };
			std::uint64_t seed{ 0 };
		};

		// Returns the default device configuration with a per-process random seed.
		static Config default_config();

		explicit AudioSystem(const Config& config);
		~AudioSystem();

		bool device_open() const noexcept;
		// True when the output is miniaudio's null backend (Config::nullBackend): audio runs but is never heard.
		bool null_backend() const noexcept;
		std::uint32_t sample_rate() const noexcept;

		// Sound bank. These functions must be called from a single thread (the Lua main thread).
		// With `live`, voices already playing a redefined looping sound switch to the new sound in place.
		bool define_sound(const std::string& name, const SoundDefinition& definition, bool live = false);
		bool has_sound(const std::string& name) const;
		const SoundDefinition* sound_definition(const std::string& name) const;
		std::optional<SoundInfo> sound_info(const std::string& name) const;
		std::vector<std::string> sound_names() const;
		// Renders every variant now instead of on first use.
		bool prepare_sound(const std::string& name);
		// A key for caching the rendered variants of a sound: it changes whenever anything that affects the rendered
		// samples does. Empty if the sound is unknown.
		std::optional<std::uint64_t> sound_render_key(const std::string& name) const;
		// Every variant of the sound, rendering any that are not rendered yet. Empty if the sound is unknown.
		std::vector<std::shared_ptr<const std::vector<float>>> sound_variants(const std::string& name);
		// Supplies previously rendered variants (from sound_variants with the same render key). Fails unless there is
		// one buffer per variant.
		bool set_sound_variants(const std::string& name, std::vector<std::vector<float>> variants);
		// Supplies interleaved stereo variants (left, right) at sfx_sample_rate, preserving their stereo field when
		// played centred. Fails unless there is one even-length buffer per variant.
		bool set_sound_variants_stereo(const std::string& name, std::vector<std::vector<float>> variants);
		// Min/max sample of variant 0 in `buckets` equal slices, for waveform previews. Empty if unknown.
		std::vector<std::pair<float, float>> sound_waveform(const std::string& name, std::uint32_t buckets);

		// Returns 0 if the sound doesn't exist, is cooling down, or has no audio.
		VoiceId play(const std::string& name, const PlayOptions& options = {});
		// Plays mono samples at sfx_sample_rate that belong to no sound: rendered on the fly and played once. The voice
		// keeps the buffer alive while it plays. Returns 0 for an empty buffer or the master bus.
		VoiceId play_buffer(std::shared_ptr<const std::vector<float>> samples, Bus bus, const PlayOptions& options = {});
		// Pitched voices use the music bus by default. Sample PCM must outlive its active sampler voices.
		VoiceId play_synth(const SynthInstrumentDefinition& definition, std::uint8_t note, float velocity = 1.0f,
			const InstrumentPlayOptions& options = {});
		VoiceId play_fm(const FmInstrumentDefinition& definition, std::uint8_t note, float velocity = 1.0f,
			const InstrumentPlayOptions& options = {});
		VoiceId play_sampler(const AudioSampleData& sample, const SamplerInstrumentDefinition& definition,
			std::uint8_t note, float velocity = 1.0f, const InstrumentPlayOptions& options = {});
		bool note_off(VoiceId id);
		bool update_voice(VoiceId id, const VoiceUpdate& update);
		void stop(VoiceId id, float fade = 0.05f);
		void stop_sound(const std::string& name, float fade = 0.05f);
		void stop_all(float fade = 0.05f);
		bool is_playing(VoiceId id) const;
		std::size_t voice_count() const;

		void set_bus_volume(Bus bus, float volume);
		float bus_volume(Bus bus) const;

		// Music. The Music assets must outlive the audio system.
		bool play_music(const Music& music, float fade = 1.0f);
		bool play_playlist(std::vector<const Music*> tracks, const PlaylistOptions& options = {});
		bool next_track(float fade = 1.0f);
		bool previous_track(float fade = 1.0f);
		void stop_music(float fade = 1.0f);
		void set_music_paused(bool paused);
		bool music_paused() const;
		// Name of the track currently playing, or empty if none (including between tracks).
		std::string current_music() const;
		bool playlist_active() const;

		// Plays a stream until it ends or is stopped. It is kept alive for as long as it is heard. On the music bus it waits
		// while music is paused. False for none, one that is playing already, or the master bus.
		bool play_stream(std::shared_ptr<AudioStream> stream, Bus bus = Bus::Music, float fade = 0.0f);
		void stop_stream(const std::shared_ptr<AudioStream>& stream, float fade = 0.1f);

		// Main-thread API. Prepared arrangements are immutable and may refer to samples that must outlive playback.
		bool define_arrangement(const std::string& name, Arrangement arrangement, std::string& error);
		std::vector<std::string> arrangement_names() const;
		std::shared_ptr<const PreparedArrangement> arrangement(const std::string& name) const;
		// A key for caching a rendering of the arrangement: it changes whenever the instruments (sample audio included),
		// notes, effects or output rate do.
		std::uint64_t arrangement_render_key(const PreparedArrangement& arrangement) const;
		// Synthesizes the whole arrangement as it plays from the start at full volume, reverb tail included. Touches no
		// shared state, so it may run on any thread. Empty when cancelled.
		std::optional<RenderedArrangement> render_arrangement(const PreparedArrangement& arrangement,
			const std::atomic<bool>* cancelled = nullptr) const;
		// Makes later plays of the arrangement stream the rendering instead of synthesizing it. Fails if the arrangement
		// is unknown or the rendering is at another sample rate.
		bool set_arrangement_rendering(const std::string& name, std::shared_ptr<const RenderedArrangement> rendered);
		bool play_arrangement(const std::string& name, float fade = 0.1f);
		void stop_arrangement(float fade = 0.1f);
		bool seek_arrangement(float positionSeconds);
		void set_arrangement_paused(bool paused);
		ArrangementPlaybackInfo arrangement_playback() const;

		// Mixes interleaved stereo float frames. Called by the device thread, or manually when no device is open.
		void mix(float* output, std::uint32_t frames) noexcept;

	private:
		struct Impl;
		std::unique_ptr<Impl> m_impl;
	};
}
