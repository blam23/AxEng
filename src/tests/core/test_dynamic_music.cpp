#include <gtest/gtest.h>

#include "axeng/core/audio/audio_sample.h"
#include "axeng/core/audio/audio_system.h"
#include "axeng/core/audio/dynamic_music.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace
{
	using namespace ax::audio;

	// 120 beats a minute at 8000 Hz: a beat is 4000 frames and a bar is 16000.
	constexpr std::uint32_t s_rate{ 8000 };
	constexpr std::size_t s_bar{ 16000 };

	// Every scene holds one value throughout, so that what comes out says which are playing.
	MusicScene scene(std::string id, MusicRole role, int bars, std::int16_t value, std::size_t tail = 0)
	{
		MusicScene out{ .id = std::move(id), .role = role, .bars = bars, .exitGrid = role == MusicRole::Ambient ? MusicGrid::HalfBar : MusicGrid::Bar,
			.loop = static_cast<std::size_t>(role) < music_states, .body = s_bar * static_cast<std::size_t>(bars) };
		out.layers.emplace_back((out.body + tail) * 2, value);
		return out;
	}

	std::shared_ptr<MusicPack> simple_pack()
	{
		auto pack{ std::make_shared<MusicPack>() };
		pack->name = "simple";
		pack->sampleRate = s_rate;
		pack->scenes = { scene("quiet", MusicRole::Ambient, 4, 1000), scene("light", MusicRole::Light, 4, 2000), scene("heavy_a", MusicRole::Heavy, 4, 3000),
			scene("heavy_b", MusicRole::Heavy, 4, 4000), scene("heavy_c", MusicRole::Heavy, 4, 5000), scene("peak", MusicRole::Peak, 4, 6000),
			scene("pickup", MusicRole::Build, 1, 7000), scene("choke", MusicRole::Choke, 1, 8000, 4000) };
		pack->transitions = { { MusicRole::Ambient, MusicRole::Heavy, MusicGrid::HalfBar, 6 }, { MusicRole::Heavy, MusicRole::Ambient, MusicGrid::HalfBar, 7 },
			{ MusicRole::Heavy, MusicRole::Peak, MusicGrid::Bar, -1 } };
		return pack;
	}

	// Reads on in odd amounts, as a device might, and keeps the left channel as whole samples.
	std::vector<int> hear(DynamicMusicPlayer& player, std::size_t frames)
	{
		std::vector<int> out{};
		std::vector<float> buffer(331 * 2);
		while (out.size() < frames)
		{
			const auto count{ std::min<std::size_t>(331, frames - out.size()) };
			player.read(buffer.data(), static_cast<std::uint32_t>(count));
			for (std::size_t i{}; i < count; ++i) out.push_back(static_cast<int>(std::lround(buffer[i * 2] * 32768.0f)));
		}
		return out;
	}

	bool is_heavy(int value) { return value == 3000 || value == 4000 || value == 5000; }

	std::vector<std::uint8_t> wav(std::size_t frames, float value)
	{
		AudioSampleData pcm{};
		pcm.sampleRate = s_rate;
		pcm.channels = 2;
		pcm.samples.assign(frames * 2, value);
		std::string error{};
		return ax::AudioSample::encode_wav(pcm, error).value_or(std::vector<std::uint8_t>{});
	}
}

TEST(DynamicMusic, RisesOnTheHalfBarByWayOfThePickup)
{
	DynamicMusicPlayer player{ 1 };
	player.set_pack(simple_pack(), 0.0f);
	auto heard{ hear(player, 3000) };
	EXPECT_EQ(heard[2000], 1000);
	player.set_state(MusicRole::Heavy);
	EXPECT_TRUE(player.status().leaving);
	heard = hear(player, 5000 + s_bar + 1000);
	// It was 3000 frames in, and the half bar is at 8000. The pickup is a bar, and what it leads to comes in on the frame.
	EXPECT_EQ(heard[4999], 1000);
	EXPECT_EQ(heard[5000 + 400], 7000);
	EXPECT_EQ(heard[5000 + s_bar - 1], 7000);
	EXPECT_TRUE(is_heavy(heard[5000 + s_bar + 400])) << heard[5000 + s_bar + 400];
	EXPECT_FALSE(player.status().bridging);
}

TEST(DynamicMusic, NeverPlaysTheSameBlockTwiceRunning)
{
	DynamicMusicPlayer player{ 7 };
	player.set_state(MusicRole::Heavy);
	player.set_pack(simple_pack(), 0.0f);
	std::set<int> all{};
	int before{};
	for (int i{}; i < 24; ++i)
	{
		const auto heard{ hear(player, s_bar * 4) };
		const int now{ heard[s_bar * 2] };
		EXPECT_TRUE(is_heavy(now));
		EXPECT_NE(now, before) << "block " << i;
		EXPECT_EQ(heard.back(), now) << "it changes at the end of the block and not before";
		before = now;
		all.insert(now);
	}
	EXPECT_EQ(all.size(), 3u);
}

TEST(DynamicMusic, ALoneLoopGoesRoundWithoutASeam)
{
	DynamicMusicPlayer player{};
	player.set_pack(simple_pack(), 0.0f);
	const auto heard{ hear(player, s_bar * 13) };
	EXPECT_TRUE(std::all_of(heard.begin() + 100, heard.end(), [](int value) { return value == 1000; }));
}

TEST(DynamicMusic, EndsOnTheChokeWhichRingsOn)
{
	DynamicMusicPlayer player{ 3 };
	player.set_state(MusicRole::Heavy);
	player.set_pack(simple_pack(), 0.0f);
	hear(player, 1000);
	player.set_state(MusicRole::Ambient);
	const auto heard{ hear(player, 7000 + s_bar + 6000) };
	EXPECT_TRUE(is_heavy(heard[6999]));
	EXPECT_EQ(heard[7000 + 400], 8000);
	// The quiet comes in under what still rings, and then has the place to itself.
	EXPECT_EQ(heard[7000 + s_bar + 400], 9000);
	EXPECT_EQ(heard[7000 + s_bar + 4400], 1000);
}

TEST(DynamicMusic, AFightThatStartsAgainCutsTheChokeShort)
{
	DynamicMusicPlayer player{ 3 };
	player.set_state(MusicRole::Heavy);
	player.set_pack(simple_pack(), 0.0f);
	hear(player, 1000);
	player.set_state(MusicRole::Ambient);
	hear(player, 7000 + 1000);
	EXPECT_EQ(player.status().scene, "choke");
	player.set_state(MusicRole::Heavy);
	hear(player, 7000 + 10);
	EXPECT_EQ(player.status().scene, "pickup");
	hear(player, s_bar);
	EXPECT_TRUE(player.status().scene.starts_with("heavy"));
}

TEST(DynamicMusic, EasesOffAtTheEndOfAPhraseAndMayThinkBetterOfIt)
{
	DynamicMusicPlayer player{};
	player.set_state(MusicRole::Peak);
	player.set_pack(simple_pack(), 0.0f);
	hear(player, 1000);
	player.set_state(MusicRole::Light);
	EXPECT_NEAR(player.status().changesIn, static_cast<float>(s_bar * 2 - 1000) / s_rate, 0.001f);
	player.set_state(MusicRole::Peak);
	EXPECT_FALSE(player.status().leaving);
	player.set_state(MusicRole::Light);
	const auto heard{ hear(player, s_bar * 2) };
	EXPECT_EQ(heard[s_bar * 2 - 1001], 6000);
	EXPECT_EQ(heard[s_bar * 2 - 1000 + 400], 2000);
}

TEST(DynamicMusic, AStateThePackLacksBecomesTheNearest)
{
	auto pack{ simple_pack() };
	std::erase_if(pack->scenes, [](const MusicScene& one) { return one.role == MusicRole::Ambient || one.role == MusicRole::Build; });
	pack->transitions.clear();
	DynamicMusicPlayer player{};
	player.set_pack(pack, 0.0f);
	hear(player, 100);
	EXPECT_EQ(player.status().scene, "light");
	player.set_state(MusicRole::Boss);
	hear(player, s_bar * 2);
	EXPECT_EQ(player.status().scene, "peak");
	// It has no rule for ending, but it does have an ending.
	player.set_state(MusicRole::Ambient);
	hear(player, s_bar / 2 + 100);
	EXPECT_EQ(player.status().scene, "choke");
	hear(player, s_bar);
	EXPECT_EQ(player.status().scene, "light");
}

TEST(DynamicMusic, StingersAndLayersAndLevels)
{
	auto pack{ simple_pack() };
	DynamicMusicPlayer player{};
	EXPECT_FALSE(player.strike());
	player.set_pack(pack, 0.0f);
	hear(player, 100);
	EXPECT_FALSE(player.strike()) << "it has none";

	pack = simple_pack();
	pack->scenes.push_back(scene("stab", MusicRole::Stinger, 1, 500));
	pack->scenes.front().layers = { std::vector<std::int16_t>(s_bar * 8, 100), std::vector<std::int16_t>(s_bar * 8, 200), std::vector<std::int16_t>(s_bar * 8, 400) };
	player.set_pack(pack, 0.0f);
	hear(player, 500);
	EXPECT_EQ(hear(player, 1).front(), 700);
	EXPECT_TRUE(player.strike());
	// The eighth is at 2000, and 501 are gone.
	auto heard{ hear(player, 2000) };
	EXPECT_EQ(heard[1498], 700);
	EXPECT_EQ(heard[1499 + 20], 1200);
	hear(player, s_bar);
	player.set_layer(2, 0.0f, 0.0f);
	EXPECT_EQ(hear(player, 100).back(), 300);
	player.set_level(0.5f, 0.1f);
	heard = hear(player, 1000);
	EXPECT_GT(heard[100], 150);
	EXPECT_EQ(heard.back(), 150);
}

TEST(DynamicMusic, AnotherPackTakesOver)
{
	DynamicMusicPlayer player{};
	player.set_pack(simple_pack(), 0.0f);
	hear(player, 1000);
	auto other{ simple_pack() };
	other->name = "other";
	other->scenes.front() = scene("elsewhere", MusicRole::Ambient, 4, 3000);
	player.set_pack(other, 0.5f);
	const auto heard{ hear(player, 5000) };
	EXPECT_NEAR(heard[2000], 2000, 20);
	EXPECT_EQ(heard[4500], 3000);
	EXPECT_EQ(player.status().pack, "other");
	player.set_pack(nullptr, 0.1f);
	EXPECT_EQ(hear(player, 2000).back(), 0);
}

TEST(DynamicMusic, LoadsAPackAndRefusesOneThatMakesNoSense)
{
	std::map<std::string, std::vector<std::uint8_t>, std::less<>> files{ { "quiet.wav", wav(s_bar * 2, 0.25f) }, { "cut.wav", wav(s_bar + 3000, 0.5f) } };
	const std::string good{ R"({ "format": "axmusic", "version": 1, "name": "a \"pack\"", "tempo": 120.00, "numerator": 4, "denominator": 4, "scenes": [
		{ "id": "quiet", "role": "ambient", "energy": 0.3, "bars": 2, "exit_grid": "half_bar", "loop": true, "file": "quiet.wav" },
		{ "id": "cut", "role": "choke", "bars": 1, "loop": false, "file": "cut.wav" } ],
		"transitions": [ { "from": "heavy", "to": "ambient", "grid": "half_bar", "bridge": "cut" }, { "from": "light", "to": "heavy", "grid": "bar", "bridge": "" } ] })" };
	const auto load{ [&](std::string json, std::string& error)
	{
		files["track.json"] = { json.begin(), json.end() };
		return load_music_pack([&](std::string_view name) -> std::optional<std::vector<std::uint8_t>>
		{
			const auto found{ files.find(name) };
			return found != files.end() ? std::optional{ found->second } : std::nullopt;
		}, s_rate, error);
	} };
	std::string error{};
	const auto pack{ load(good, error) };
	ASSERT_TRUE(pack) << error;
	EXPECT_EQ(pack->name, "a \"pack\"");
	ASSERT_EQ(pack->scenes.size(), 2u);
	EXPECT_EQ(pack->scenes[0].layers[0].size(), s_bar * 2 * 2);
	EXPECT_EQ(pack->scenes[0].exitGrid, MusicGrid::HalfBar);
	EXPECT_EQ(pack->scenes[1].layers[0].size(), (s_bar + 3000) * 2) << "what plays once keeps its tail";
	ASSERT_EQ(pack->transitions.size(), 2u);
	EXPECT_EQ(pack->transitions[0].bridge, 1);
	EXPECT_EQ(pack->transitions[1].bridge, -1);

	const auto refused{ [&](std::string_view from, std::string_view to)
	{
		auto json{ good };
		const auto at{ json.find(from) };
		json.replace(at, from.size(), to);
		const bool none{ !load(json, error) };
		EXPECT_FALSE(none && error.empty());
		return none;
	} };
	EXPECT_TRUE(refused("120.00", "0"));
	EXPECT_TRUE(refused("quiet.wav", "gone.wav"));
	EXPECT_TRUE(refused("quiet.wav", "../quiet.wav"));
	EXPECT_TRUE(refused("\"bars\": 2", "\"bars\": 3")) << "it is not as long as it says";
	EXPECT_TRUE(refused("\"ambient\"", "\"sideways\""));
	EXPECT_TRUE(refused("\"bridge\": \"cut\"", "\"bridge\": \"quiet\"")) << "a bridge has to end";
	EXPECT_TRUE(refused("\"\" } ] }", "\"\" }")) << "it is cut short";
}

TEST(DynamicMusic, PlaysOnItsBus)
{
	AudioSystem audio{ AudioSystem::Config{ .openDevice = false, .manualMix = true, .sampleRate = s_rate, .seed = 1 } };
	const auto player{ std::make_shared<DynamicMusicPlayer>() };
	player->set_pack(simple_pack(), 0.0f);
	EXPECT_FALSE(audio.play_stream(nullptr));
	EXPECT_FALSE(audio.play_stream(player, Bus::Master));
	ASSERT_TRUE(audio.play_stream(player));
	EXPECT_FALSE(audio.play_stream(player)) << "it is playing already";
	std::vector<float> out(4000 * 2);
	const auto last{ [&] { audio.mix(out.data(), 4000); return static_cast<int>(std::lround(out.back() * 32768.0f)); } };
	EXPECT_EQ(last(), 1000);
	audio.set_bus_volume(Bus::Music, 0.5f);
	EXPECT_EQ(last(), 500);
	audio.set_bus_volume(Bus::Sfx, 0.0f);
	EXPECT_EQ(last(), 500);
	audio.set_music_paused(true);
	const auto before{ player->status().bar };
	EXPECT_EQ(last(), 0);
	EXPECT_EQ(player->status().bar, before);
	audio.set_music_paused(false);
	audio.stop_stream(player, 0.1f);
	EXPECT_EQ(last(), 0);
	EXPECT_TRUE(audio.play_stream(player));
}

TEST(DynamicMusic, DecodesToOneChannelAtAnotherRate)
{
	const auto samples{ decode_audio_mono(wav(8000, 0.5f), 16000) };
	ASSERT_TRUE(samples);
	EXPECT_NEAR(static_cast<double>(samples->size()), 16000.0, 64.0);
	EXPECT_NEAR((*samples)[8000], 0.5f, 0.01f);
	EXPECT_FALSE(decode_audio_mono({}, 16000));
	EXPECT_FALSE(decode_audio_mono(std::vector<std::uint8_t>{ 1, 2, 3, 4 }, 16000));
}