#pragma once

#include <cstdint>

namespace ax::audio
{
	// Sound made as it plays, by something other than the engine's own voices (AudioSystem::play_stream).
	class AudioStream
	{
	public:
		virtual ~AudioStream() = default;
		// Writes that many interleaved stereo frames at the audio system's sample rate, over whatever the buffer holds. False
		// once there is nothing more to come. Called on the audio thread, so it must neither block nor allocate.
		virtual bool read(float* stereo, std::uint32_t frames) noexcept = 0;
	};
}
