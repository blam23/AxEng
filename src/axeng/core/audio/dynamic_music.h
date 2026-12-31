#pragma once

#include "axeng/core/audio/audio_stream.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ax::audio
{
	// What a scene of a music pack is for. The first five are states the music can be in, weakest first.
	enum class MusicRole : std::uint8_t { Ambient, Light, Heavy, Peak, Boss, Build, Choke, Stinger };
	constexpr std::size_t music_states{ 5 };
	std::string_view music_role_name(MusicRole) noexcept;
	std::optional<MusicRole> music_role_from_name(std::string_view) noexcept;

	// Where one scene may give way to another. A phrase is two bars.
	enum class MusicGrid : std::uint8_t { Beat, HalfBar, Bar, Phrase };

	struct MusicScene
	{
		std::string id{};
		MusicRole role{ MusicRole::Heavy };
		int bars{ 4 };
		MusicGrid exitGrid{ MusicGrid::Bar };
		bool loop{ true };
		// Interleaved 16-bit stereo: the whole mix, or its base, rhythm and lead apart. A loop is exactly `body` frames long; what
		// plays once may ring on past it.
		std::vector<std::vector<std::int16_t>> layers{};
		std::size_t body{}; // frames
	};

	struct MusicTransition
	{
		MusicRole from{}, to{};
		MusicGrid grid{ MusicGrid::Bar };
		int bridge{ -1 }; // a scene played once in between, or -1
	};

	// One piece of music as scenes of the same tempo, to be put together as it plays. Never changes once made.
	struct MusicPack
	{
		std::string name{};
		double tempo{ 120.0 }; // quarter notes a minute
		int numerator{ 4 }, denominator{ 4 };
		std::uint32_t sampleRate{ 48000 };
		std::vector<MusicScene> scenes{};
		std::vector<MusicTransition> transitions{};

		double frames_per_beat() const noexcept { return sampleRate * 60.0 / tempo; }
		double frames_per_bar() const noexcept { return frames_per_beat() * numerator * 4.0 / denominator; }
	};

	// A file of the pack by its name there, or none.
	using MusicFileReader = std::function<std::optional<std::vector<std::uint8_t>>(std::string_view file)>;
	// Reads track.json and decodes every clip it names (wav, ogg, flac or mp3) to `sampleRate`. That takes a while, and may be done
	// on any thread. Null, and why, if any of it is missing or makes no sense. The format is in docs/audio.md.
	std::shared_ptr<const MusicPack> load_music_pack(const MusicFileReader& read, std::uint32_t sampleRate, std::string& error);

	// Plays a pack, moving between its states in time with the music. Give it to AudioSystem::play_stream. Everything but read
	// may be called from any one other thread.
	class DynamicMusicPlayer : public AudioStream
	{
	public:
		explicit DynamicMusicPlayer(std::uint64_t seed = 0);
		~DynamicMusicPlayer() override;
		DynamicMusicPlayer(const DynamicMusicPlayer&) = delete;
		DynamicMusicPlayer& operator=(const DynamicMusicPlayer&) = delete;

		// What was playing fades out as this fades in. Null for silence. It must be at the audio system's sample rate.
		void set_pack(std::shared_ptr<const MusicPack>, float fade = 1.5f);
		// One of the first five roles. The music gets there by the pack's own transitions; a state the pack has no scene for
		// becomes the nearest that it has, weaker rather than stronger.
		void set_state(MusicRole);
		void set_level(float gain, float seconds);
		// How loud base (0), rhythm (1) and lead (2) are, in scenes that have them apart.
		void set_layer(std::size_t layer, float gain, float seconds);
		// One of the pack's stingers over the music, on the next eighth note. False if it has none.
		bool strike();

		struct Status
		{
			std::string pack{}, scene{};
			MusicRole state{}; // that was asked for
			bool bridging{}, leaving{}; // leaving: it is to change at `changesIn`
			int bar{}, beat{}; // from 1
			float changesIn{}, level{}; // seconds; gain
		};
		Status status() const;

		bool read(float* stereo, std::uint32_t frames) noexcept override;

	private:
		struct Impl;
		std::unique_ptr<Impl> m_impl;
	};
}
