/*
 * Unit tests for silence detection, the silence edits, undo/redo and the WAV
 * reader, on synthetic audio; the fade and normalize tests in edit_test.h
 * are built into the same program. Build and run with tests/run.sh; needs only a
 * C++11 compiler (no Haiku kits).
 *
 * The "tone" used here is a sine at a quarter of the sample rate with a 45
 * degree phase, so every one of its samples is +-0.707 of its amplitude: it
 * never dips under the threshold, which makes the expected silence
 * boundaries exact sample positions rather than "somewhere near a zero
 * crossing". A 1 kHz sine is tested separately for that case.
 */

#include "../AudioCore.h"
#include "../WavFile.h"

#include <stdio.h>
#include <stdlib.h>

#include <string>
#include <vector>


static int sFailures = 0;
static int sChecks = 0;

#define CHECK(cond) \
	do { \
		sChecks++; \
		if (!(cond)) { \
			sFailures++; \
			fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
				#cond); \
		} \
	} while (0)

#define CHECK_EQ(a, b) \
	do { \
		sChecks++; \
		long long _a = (long long)(a), _b = (long long)(b); \
		if (_a != _b) { \
			sFailures++; \
			fprintf(stderr, "%s:%d: %s == %s failed: %lld != %lld\n", \
				__FILE__, __LINE__, #a, #b, _a, _b); \
		} \
	} while (0)


// --- signal building -------------------------------------------------------

struct Signal {
	std::vector<float>	samples;
	int32_t				channels;
	uint32_t			rate;

	Signal(int32_t c, uint32_t r) : channels(c), rate(r) {}
	int64_t Frames() const { return (int64_t)samples.size() / channels; }
};

static uint32_t sSeed = 12345;

// Random sign, random magnitude between half the amplitude and all of it:
// noise whose every sample stays on its side of a threshold, so where a
// noise segment starts and ends is known to the sample.
static float
noise_value(float amplitude)
{
	sSeed = sSeed * 1664525u + 1013904223u;
	float magnitude = amplitude * (0.5f + (sSeed >> 9) / 16777216.0f);
	return (sSeed & 0x100) ? magnitude : -magnitude;
}

enum segment_kind { kZero, kTone, kNoise };

// Appends `frames` frames; per channel the kind and amplitude can differ.
static void
add_segment(Signal& s, int64_t frames, const segment_kind* kinds,
	const float* amplitudes)
{
	for (int64_t f = 0; f < frames; f++) {
		for (int32_t c = 0; c < s.channels; c++) {
			float v = 0;
			switch (kinds[c]) {
				case kZero: v = 0; break;
				case kTone:
				{
					// fs/4 at 45 degrees: +a, +a, -a, -a (times 0.7071).
					static const float kPattern[4]
						= { 0.70710678f, 0.70710678f, -0.70710678f,
							-0.70710678f };
					v = amplitudes[c] * kPattern[(s.Frames() + f) & 3];
					break;
				}
				case kNoise: v = noise_value(amplitudes[c]); break;
			}
			s.samples.push_back(v);
		}
	}
}

static void
add_mono(Signal& s, int64_t frames, segment_kind kind, float amplitude)
{
	segment_kind kinds[2] = { kind, kind };
	float amps[2] = { amplitude, amplitude };
	add_segment(s, frames, kinds, amps);
}

static bool
same_frames(const float* a, const float* b, int64_t frames, int32_t channels)
{
	return frames == 0
		|| memcmp(a, b, frames * channels * sizeof(float)) == 0;
}

static bool
buffer_equals(const AudioBuffer& buffer, const Signal& s)
{
	return buffer.Frames() == s.Frames() && buffer.Channels() == s.channels
		&& buffer.Rate() == s.rate
		&& same_frames(buffer.Data(), s.samples.data(), s.Frames(),
			s.channels);
}

static void
load(AudioBuffer& buffer, const Signal& s)
{
	buffer.Assign(s.samples.data(), s.Frames(), s.channels, s.rate);
}


// --- WAV encoding for the format tests --------------------------------------

static void
put16(std::vector<uint8_t>& out, uint32_t v)
{
	out.push_back((uint8_t)v);
	out.push_back((uint8_t)(v >> 8));
}

static void
put32(std::vector<uint8_t>& out, uint32_t v)
{
	put16(out, v & 0xffff);
	put16(out, v >> 16);
}

static long
clamp_round(double v, long low, long high)
{
	double r = floor(v + 0.5);
	if (r < low)
		return low;
	if (r > high)
		return high;
	return (long)r;
}

// tag 1 (PCM) or 3 (float); extensible wraps it in WAVE_FORMAT_EXTENSIBLE.
// extraChannels adds channels the reader is expected to drop.
static std::vector<uint8_t>
encode_wav(const Signal& s, uint16_t tag, uint16_t bits, bool extensible,
	int32_t extraChannels = 0, bool oddChunk = false)
{
	int32_t fileChannels = s.channels + extraChannels;
	uint32_t sampleBytes = bits / 8;
	uint32_t blockAlign = sampleBytes * fileChannels;
	std::vector<uint8_t> data;
	for (int64_t f = 0; f < s.Frames(); f++) {
		for (int32_t c = 0; c < fileChannels; c++) {
			double v = c < s.channels ? s.samples[f * s.channels + c] : 0.9;
			if (tag == 3 && bits == 32) {
				float x = (float)v;
				uint32_t u;
				memcpy(&u, &x, 4);
				put32(data, u);
			} else if (tag == 3) {
				uint64_t u;
				memcpy(&u, &v, 8);
				put32(data, (uint32_t)u);
				put32(data, (uint32_t)(u >> 32));
			} else if (bits == 8) {
				data.push_back((uint8_t)(clamp_round(v * 128, -128, 127)
					+ 128));
			} else if (bits == 16) {
				put16(data, (uint16_t)clamp_round(v * 32768, -32768, 32767));
			} else if (bits == 24) {
				long x = clamp_round(v * 8388608, -8388608, 8388607);
				data.push_back((uint8_t)x);
				data.push_back((uint8_t)(x >> 8));
				data.push_back((uint8_t)(x >> 16));
			} else {
				long long x = (long long)floor(v * 2147483648.0 + 0.5);
				if (x > 2147483647LL)
					x = 2147483647LL;
				put32(data, (uint32_t)x);
			}
		}
	}

	std::vector<uint8_t> fmt;
	put16(fmt, extensible ? 0xfffe : tag);
	put16(fmt, fileChannels);
	put32(fmt, s.rate);
	put32(fmt, s.rate * blockAlign);
	put16(fmt, blockAlign);
	put16(fmt, bits);
	if (extensible) {
		put16(fmt, 22);
		put16(fmt, bits);
		put32(fmt, fileChannels == 1 ? 4 : 3);
		put16(fmt, tag);
		static const uint8_t kGuidTail[14] = { 0x00, 0x00, 0x00, 0x00, 0x10,
			0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 };
		fmt.insert(fmt.end(), kGuidTail, kGuidTail + 14);
	}

	std::vector<uint8_t> out;
	out.insert(out.end(), (const uint8_t*)"RIFF", (const uint8_t*)"RIFF" + 4);
	put32(out, 0);	// filled in below
	out.insert(out.end(), (const uint8_t*)"WAVE", (const uint8_t*)"WAVE" + 4);
	out.insert(out.end(), (const uint8_t*)"fmt ", (const uint8_t*)"fmt " + 4);
	put32(out, (uint32_t)fmt.size());
	out.insert(out.end(), fmt.begin(), fmt.end());
	if (oddChunk) {
		// An odd-sized chunk is followed by a pad byte the reader must skip.
		out.insert(out.end(), (const uint8_t*)"LIST",
			(const uint8_t*)"LIST" + 4);
		put32(out, 3);
		out.push_back('a'); out.push_back('b'); out.push_back('c');
		out.push_back(0);
	}
	out.insert(out.end(), (const uint8_t*)"data", (const uint8_t*)"data" + 4);
	put32(out, (uint32_t)data.size());
	out.insert(out.end(), data.begin(), data.end());
	uint32_t riff = (uint32_t)out.size() - 8;
	out[4] = (uint8_t)riff; out[5] = (uint8_t)(riff >> 8);
	out[6] = (uint8_t)(riff >> 16); out[7] = (uint8_t)(riff >> 24);
	return out;
}


// --- the test signals -------------------------------------------------------

// Mono at 48 kHz, -45 dBFS / 0.5 s defaults:
//   [0, 24000)          0.5 s digital silence        -> silence 1
//   [24000, 72000)      1.0 s tone, a=0.5
//   [72000, 105600)     0.7 s digital silence        -> silence 2
//   [105600, 115200)    0.2 s tone, a=0.25
//   [115200, 129600)    0.3 s digital silence        (too short)
//   [129600, 177600)    1.0 s loud noise, a=0.3
//   [177600, 206400)    0.6 s noise at -60 dBFS      -> silence 3 (to the end)
static Signal
mono_signal()
{
	Signal s(1, 48000);
	add_mono(s, 24000, kZero, 0);
	add_mono(s, 48000, kTone, 0.5f);
	add_mono(s, 33600, kZero, 0);
	add_mono(s, 9600, kTone, 0.25f);
	add_mono(s, 14400, kZero, 0);
	add_mono(s, 48000, kNoise, 0.3f);
	add_mono(s, 28800, kNoise, 0.001f);
	return s;
}

static void
check_mono_silences(const std::vector<FrameRange>& r, const char* what)
{
	CHECK_EQ(r.size(), 3);
	if (r.size() != 3) {
		fprintf(stderr, "  (%s)\n", what);
		for (size_t i = 0; i < r.size(); i++) {
			fprintf(stderr, "  [%lld, %lld)\n", (long long)r[i].start,
				(long long)r[i].end);
		}
		return;
	}
	CHECK_EQ(r[0].start, 0);		CHECK_EQ(r[0].end, 24000);
	CHECK_EQ(r[1].start, 72000);	CHECK_EQ(r[1].end, 105600);
	CHECK_EQ(r[2].start, 177600);	CHECK_EQ(r[2].end, 206400);
}

// Stereo at 44.1 kHz, the channels disagreeing on purpose:
//   [0, 22050)        both silent                   -> silence 1
//   [22050, 66150)    left tone, right silent       (not silence)
//   (silent = noise at -66 dBFS throughout)
//   [66150, 88200)    both silent, 0.5 s exactly    -> silence 2
//   [88200, 110250)   left silent, right noise      (not silence)
//   [110250, 132299)  both silent, 1 frame short of 0.5 s (too short)
//   [132299, 154349)  both tone
static Signal
stereo_signal()
{
	// "Silent" here is noise at -66 dBFS rather than digital zero, so that
	// every sample differs and the tests can tell which ones were kept.
	Signal s(2, 44100);
	segment_kind nn[2] = { kNoise, kNoise };
	segment_kind tn[2] = { kTone, kNoise };
	segment_kind tt[2] = { kTone, kTone };
	float quiet[2] = { 0.0005f, 0.0005f };
	float loud[2] = { 0.4f, 0.4f };
	float toneLeft[2] = { 0.4f, 0.0005f };
	float noiseRight[2] = { 0.0005f, 0.4f };
	add_segment(s, 22050, nn, quiet);
	add_segment(s, 44100, tn, toneLeft);
	add_segment(s, 22050, nn, quiet);
	add_segment(s, 22050, nn, noiseRight);
	add_segment(s, 22049, nn, quiet);
	add_segment(s, 22050, tt, loud);
	return s;
}


// --- tests -----------------------------------------------------------------

static void
test_detect_mono()
{
	Signal s = mono_signal();
	SilenceParams params;
	check_mono_silences(find_silences(s.samples.data(), s.Frames(), 1,
		s.rate, params), "mono float");

	// A shorter minimum picks up the 0.3 s pause as well.
	params.minSeconds = 0.25;
	std::vector<FrameRange> r = find_silences(s.samples.data(), s.Frames(), 1,
		s.rate, params);
	CHECK_EQ(r.size(), 4);
	if (r.size() == 4) {
		CHECK_EQ(r[2].start, 115200);
		CHECK_EQ(r[2].end, 129600);
	}

	// A threshold under the quiet noise (-60 dBFS peak) no longer calls it
	// silence: the last region goes.
	params.minSeconds = 0.5;
	params.thresholdDb = -70;
	r = find_silences(s.samples.data(), s.Frames(), 1, s.rate, params);
	CHECK_EQ(r.size(), 2);
	CHECK_EQ(r.back().end, 105600);
}

static void
test_detect_stereo()
{
	Signal s = stereo_signal();
	SilenceParams params;
	std::vector<FrameRange> r = find_silences(s.samples.data(), s.Frames(), 2,
		s.rate, params);
	CHECK_EQ(r.size(), 2);
	if (r.size() == 2) {
		CHECK_EQ(r[0].start, 0);
		CHECK_EQ(r[0].end, 22050);
		CHECK_EQ(r[1].start, 66150);
		CHECK_EQ(r[1].end, 88200);
	}
}

static void
test_threshold_and_length_edges()
{
	// A sample exactly at the threshold is not silent; one just under is.
	float t = db_to_linear(-40);
	std::vector<float> d(100, 0.0f);
	d[50] = t;
	std::vector<FrameRange> r = find_silences(d.data(), 100, 1, t, 10);
	CHECK_EQ(r.size(), 2);
	if (r.size() == 2) {
		CHECK_EQ(r[0].end, 50);
		CHECK_EQ(r[1].start, 51);
	}
	d[50] = nextafterf(t, 0);
	r = find_silences(d.data(), 100, 1, t, 10);
	CHECK_EQ(r.size(), 1);

	// Negative samples count by magnitude.
	d[50] = -t;
	r = find_silences(d.data(), 100, 1, t, 10);
	CHECK_EQ(r.size(), 2);

	// Run length exactly the minimum: found; one less: not.
	std::vector<float> e(30, 0.5f);
	for (int i = 10; i < 20; i++)
		e[i] = 0;
	r = find_silences(e.data(), 30, 1, t, 10);
	CHECK_EQ(r.size(), 1);
	r = find_silences(e.data(), 30, 1, t, 11);
	CHECK_EQ(r.size(), 0);

	// Seconds to frames rounds to the nearest frame.
	CHECK_EQ(seconds_to_frames(0.5, 44100), 22050);
	CHECK_EQ(seconds_to_frames(0.3, 48000), 14400);
	CHECK_EQ(seconds_to_frames(0.00001, 48000), 0);
	CHECK_EQ(seconds_to_frames(-1, 48000), 0);

	// Nothing to look at.
	CHECK_EQ(find_silences(NULL, 0, 1, t, 10).size(), 0);
}

static void
test_sine_1khz()
{
	// A real 1 kHz sine: its samples do get close to zero, but only a couple
	// at a time, so the tone is never cut and the pauses end within one
	// sample period of where the tone starts.
	Signal s(1, 48000);
	add_mono(s, 48000, kZero, 0);
	for (int i = 0; i < 48000; i++)
		s.samples.push_back(0.5f * (float)sin(2 * M_PI * 1000 * i / 48000.0));
	add_mono(s, 48000, kZero, 0);
	SilenceParams params;
	std::vector<FrameRange> r = find_silences(s.samples.data(), s.Frames(), 1,
		s.rate, params);
	CHECK_EQ(r.size(), 2);
	if (r.size() == 2) {
		// sin(0) = 0 is silent, the next sample (0.065) is not.
		CHECK_EQ(r[0].end, 48001);
		CHECK(r[1].start >= 96000 - 2 && r[1].start <= 96000);
		CHECK_EQ(r[1].end, 144000);
	}
}

static void
test_formats()
{
	struct Format { uint16_t tag, bits; bool ext; const char* name; };
	static const Format kFormats[] = {
		{ 1, 8, false, "PCM u8" }, { 1, 16, false, "PCM s16" },
		{ 1, 24, false, "PCM s24" }, { 1, 32, false, "PCM s32" },
		{ 3, 32, false, "float32" }, { 3, 64, false, "float64" },
		{ 1, 16, true, "extensible s16" }, { 1, 24, true, "extensible s24" },
		{ 3, 32, true, "extensible float32" }
	};
	Signal mono = mono_signal();
	Signal stereo = stereo_signal();
	SilenceParams params;
	for (size_t i = 0; i < sizeof(kFormats) / sizeof(kFormats[0]); i++) {
		const Format& f = kFormats[i];
		std::vector<float> samples;
		int32_t channels = 0;
		WavInfo info;

		std::vector<uint8_t> bytes = encode_wav(mono, f.tag, f.bits, f.ext);
		CHECK_EQ(wav_decode(bytes.data(), bytes.size(), &samples, &channels,
			&info), kWavOK);
		CHECK_EQ(channels, 1);
		CHECK_EQ(info.rate, 48000);
		CHECK_EQ(info.bitsPerSample, f.bits);
		CHECK_EQ((int64_t)samples.size(), mono.Frames());
		check_mono_silences(find_silences(samples.data(),
			(int64_t)samples.size(), 1, 48000, params), f.name);

		bytes = encode_wav(stereo, f.tag, f.bits, f.ext);
		CHECK_EQ(wav_decode(bytes.data(), bytes.size(), &samples, &channels,
			&info), kWavOK);
		CHECK_EQ(channels, 2);
		CHECK_EQ(info.rate, 44100);
		std::vector<FrameRange> r = find_silences(samples.data(),
			(int64_t)samples.size() / 2, 2, 44100, params);
		CHECK_EQ(r.size(), 2);
		if (r.size() == 2) {
			CHECK_EQ(r[0].end, 22050);
			CHECK_EQ(r[1].start, 66150);
			CHECK_EQ(r[1].end, 88200);
		} else
			fprintf(stderr, "  (stereo %s)\n", f.name);

		// Float formats come back bit-exact (float64 through a double).
		if (f.tag == 3) {
			std::vector<float> again;
			bytes = encode_wav(mono, f.tag, f.bits, f.ext);
			wav_decode(bytes.data(), bytes.size(), &again, &channels, NULL);
			CHECK(again == mono.samples);
		}
	}
}

static void
test_wav_details()
{
	std::vector<float> samples;
	int32_t channels = 0;
	WavInfo info;

	// Exact integer decoding, including the most negative values.
	Signal s(1, 8000);
	s.samples.push_back(-1.0f);
	s.samples.push_back(0.5f);
	s.samples.push_back(-0.5f);
	s.samples.push_back(0.0f);
	std::vector<uint8_t> bytes = encode_wav(s, 1, 24, false);
	CHECK_EQ(wav_decode(bytes.data(), bytes.size(), &samples, &channels,
		&info), kWavOK);
	CHECK(samples.size() == 4 && samples[0] == -1.0f && samples[1] == 0.5f
		&& samples[2] == -0.5f && samples[3] == 0.0f);
	bytes = encode_wav(s, 1, 8, false);
	wav_decode(bytes.data(), bytes.size(), &samples, &channels, &info);
	CHECK(samples.size() == 4 && samples[0] == -1.0f && samples[1] == 0.5f
		&& samples[2] == -0.5f && samples[3] == 0.0f);

	// More than two channels: the first two are kept.
	Signal st = stereo_signal();
	bytes = encode_wav(st, 1, 16, true, 2);
	CHECK_EQ(wav_decode(bytes.data(), bytes.size(), &samples, &channels,
		&info), kWavOK);
	CHECK_EQ(info.fileChannels, 4);
	CHECK_EQ(channels, 2);
	CHECK_EQ((int64_t)samples.size(), st.Frames() * 2);
	CHECK_EQ(find_silences(samples.data(), st.Frames(), 2, 44100,
		SilenceParams()).size(), 2);

	// An odd-sized chunk before the data, with its pad byte.
	bytes = encode_wav(s, 1, 16, false, 0, true);
	CHECK_EQ(wav_decode(bytes.data(), bytes.size(), &samples, &channels,
		&info), kWavOK);
	CHECK_EQ(samples.size(), 4);

	// A data chunk that claims more than the file has: whole frames only.
	bytes = encode_wav(st, 1, 16, false);
	bytes.resize(bytes.size() - 3);
	CHECK_EQ(wav_decode(bytes.data(), bytes.size(), &samples, &channels,
		&info), kWavOK);
	CHECK_EQ((int64_t)samples.size(), (st.Frames() - 1) * 2);

	// Not a WAV, unsupported encoding, damaged header.
	const char* text = "hello, this is not audio";
	CHECK_EQ(wav_decode((const uint8_t*)text, strlen(text), &samples,
		&channels, &info), kWavNotWav);
	bytes = encode_wav(s, 1, 16, false);
	bytes[20] = 2;	// MS ADPCM
	CHECK_EQ(wav_decode(bytes.data(), bytes.size(), &samples, &channels,
		&info), kWavUnsupported);
	bytes = encode_wav(s, 1, 16, false);
	bytes[22] = 0;	// zero channels
	CHECK_EQ(wav_decode(bytes.data(), bytes.size(), &samples, &channels,
		&info), kWavDamaged);
	bytes = encode_wav(s, 1, 16, false);
	bytes.resize(36);	// header only, no data chunk
	CHECK_EQ(wav_decode(bytes.data(), bytes.size(), &samples, &channels,
		&info), kWavDamaged);

	// The writer's output reads back within 16-bit precision.
	Signal m = mono_signal();
	FILE* file = tmpfile();
	CHECK(file != NULL);
	if (file != NULL) {
		CHECK(wav_write16(file, m.samples.data(), m.Frames(), 1, m.rate));
		long size = ftell(file);
		std::vector<uint8_t> back(size);
		rewind(file);
		CHECK_EQ(fread(back.data(), 1, size, file), size);
		fclose(file);
		CHECK_EQ(wav_decode(back.data(), back.size(), &samples, &channels,
			&info), kWavOK);
		CHECK_EQ((int64_t)samples.size(), m.Frames());
		check_mono_silences(find_silences(samples.data(), m.Frames(), 1,
			m.rate, SilenceParams()), "16-bit export");
	}
}

static void
test_actions_mono()
{
	Signal s = mono_signal();
	SilenceParams params;	// -45 dBFS, 0.5 s, shorten to 0.3 s
	const float* src = s.samples.data();

	// Trim: [0, 24000) and [177600, 206400) go.
	{
		AudioBuffer buffer;
		load(buffer, s);
		EditHistory history;
		int64_t removed = 0;
		CHECK_EQ(apply_silence_action(buffer, &history, kSilenceTrimEnds,
			params, &removed), kSilenceApplied);
		CHECK_EQ(removed, 24000 + 28800);
		CHECK_EQ(buffer.Frames(), 177600 - 24000);
		CHECK(same_frames(buffer.Data(), src + 24000, 177600 - 24000, 1));
		CHECK_EQ(history.UndoSteps(), 1);

		CHECK(history.Undo(buffer));
		CHECK(buffer_equals(buffer, s));
		CHECK(history.Redo(buffer));
		CHECK_EQ(buffer.Frames(), 177600 - 24000);
		CHECK(same_frames(buffer.Data(), src + 24000, 177600 - 24000, 1));

		// Again: nothing left at either end.
		CHECK_EQ(apply_silence_action(buffer, &history, kSilenceTrimEnds,
			params), kSilenceNothingFound);
		CHECK_EQ(history.UndoSteps(), 1);
	}

	// Remove all: the three silences go, everything else stays in order.
	{
		AudioBuffer buffer;
		load(buffer, s);
		EditHistory history;
		int64_t removed = 0;
		CHECK_EQ(apply_silence_action(buffer, &history, kSilenceRemoveAll,
			params, &removed), kSilenceApplied);
		CHECK_EQ(removed, 24000 + 33600 + 28800);
		CHECK_EQ(buffer.Frames(), 48000 + 9600 + 14400 + 48000);
		CHECK(same_frames(buffer.Data(), src + 24000, 48000, 1));
		CHECK(same_frames(buffer.Data() + 48000, src + 105600, 72000, 1));
		CHECK_EQ(history.UndoSteps(), 1);
		CHECK(history.Undo(buffer));
		CHECK(buffer_equals(buffer, s));
		CHECK(!history.CanUndo());
		CHECK(history.CanRedo());
	}

	// Shorten to 0.3 s = 14400 frames: 7200 kept on each side of a pause.
	{
		AudioBuffer buffer;
		load(buffer, s);
		EditHistory history;
		int64_t removed = 0;
		CHECK_EQ(apply_silence_action(buffer, &history, kSilenceShorten,
			params, &removed), kSilenceApplied);
		CHECK_EQ(removed, (24000 - 14400) + (33600 - 14400)
			+ (28800 - 14400));
		CHECK_EQ(buffer.Frames(), 206400 - removed);
		const float* d = buffer.Data();
		int64_t at = 0;
		// silence 1, shortened: [0, 7200) + [16800, 24000)
		CHECK(same_frames(d + at, src, 7200, 1)); at += 7200;
		CHECK(same_frames(d + at, src + 16800, 7200 + 48000, 1));
		at += 7200 + 48000;
		// silence 2: [72000, 79200) + [98400, 105600)
		CHECK(same_frames(d + at, src + 72000, 7200, 1)); at += 7200;
		CHECK(same_frames(d + at, src + 98400, 7200 + 9600 + 14400 + 48000
			+ 7200, 1));
		at += 7200 + 9600 + 14400 + 48000 + 7200;
		// silence 3 (to the end): [177600, 184800) + [199200, 206400)
		CHECK(same_frames(d + at, src + 199200, 7200, 1)); at += 7200;
		CHECK_EQ(at, buffer.Frames());

		// The shortened pauses are now under the minimum length.
		CHECK_EQ(find_silences(buffer.Data(), buffer.Frames(), 1,
			buffer.Rate(), params).size(), 0);

		CHECK(history.Undo(buffer));
		CHECK(buffer_equals(buffer, s));
	}
}

static void
test_actions_stereo()
{
	Signal s = stereo_signal();
	SilenceParams params;
	const float* src = s.samples.data();

	AudioBuffer buffer;
	load(buffer, s);
	EditHistory history;

	// Trim takes only the leading silence: the end is tone.
	CHECK_EQ(apply_silence_action(buffer, &history, kSilenceTrimEnds,
		params), kSilenceApplied);
	CHECK_EQ(buffer.Frames(), s.Frames() - 22050);
	CHECK(same_frames(buffer.Data(), src + 22050 * 2, s.Frames() - 22050, 2));

	// Remove all, on top of that: the 0.5 s silence goes too, the one a frame
	// short of 0.5 s stays.
	CHECK_EQ(apply_silence_action(buffer, &history, kSilenceRemoveAll,
		params), kSilenceApplied);
	CHECK_EQ(buffer.Frames(), s.Frames() - 22050 - 22050);
	CHECK(same_frames(buffer.Data(), src + 22050 * 2, 44100, 2));
	CHECK(same_frames(buffer.Data() + 44100 * 2, src + 88200 * 2,
		s.Frames() - 88200, 2));
	CHECK_EQ(history.UndoSteps(), 2);

	// Odd shorten length: 3 frames, 1 kept before and 2 after.
	params.shortenSeconds = 3.0 / 44100;
	AudioBuffer other;
	load(other, s);
	CHECK_EQ(apply_silence_action(other, NULL, kSilenceShorten, params),
		kSilenceApplied);
	CHECK_EQ(other.Frames(), s.Frames() - (22050 - 3) - (22050 - 3));
	CHECK(same_frames(other.Data(), src, 1, 2));
	CHECK(same_frames(other.Data() + 2, src + 22048 * 2, 2 + 44100 + 1, 2));
	CHECK(same_frames(other.Data() + (3 + 44100 + 1) * 2, src + 88198 * 2,
		s.Frames() - 88198, 2));

	// Two undos step back one action at a time.
	CHECK(history.Undo(buffer));
	CHECK_EQ(buffer.Frames(), s.Frames() - 22050);
	CHECK(same_frames(buffer.Data(), src + 22050 * 2, s.Frames() - 22050, 2));
	CHECK(history.Undo(buffer));
	CHECK(buffer_equals(buffer, s));
	CHECK(!history.Undo(buffer));
	CHECK(buffer_equals(buffer, s));
	CHECK(history.Redo(buffer));
	CHECK(history.Redo(buffer));
	CHECK(!history.Redo(buffer));
	CHECK_EQ(buffer.Frames(), s.Frames() - 44100);
}

static void
test_nothing_and_everything()
{
	SilenceParams params;
	EditHistory history;

	// All tone: nothing found, nothing recorded.
	Signal tone(1, 48000);
	add_mono(tone, 48000, kTone, 0.5f);
	AudioBuffer buffer;
	load(buffer, tone);
	for (int a = kSilenceTrimEnds; a <= kSilenceShorten; a++) {
		CHECK_EQ(apply_silence_action(buffer, &history, (silence_action)a,
			params), kSilenceNothingFound);
	}
	CHECK(buffer_equals(buffer, tone));
	CHECK_EQ(history.UndoSteps(), 0);

	// All silent: refused rather than leaving an empty document, except
	// shortening, which leaves the set length.
	Signal quiet(2, 48000);
	add_mono(quiet, 96000, kNoise, 0.0005f);
	load(buffer, quiet);
	CHECK_EQ(apply_silence_action(buffer, &history, kSilenceTrimEnds,
		params), kSilenceAllSilent);
	CHECK_EQ(apply_silence_action(buffer, &history, kSilenceRemoveAll,
		params), kSilenceAllSilent);
	CHECK(buffer_equals(buffer, quiet));
	CHECK_EQ(history.UndoSteps(), 0);
	CHECK_EQ(apply_silence_action(buffer, &history, kSilenceShorten, params),
		kSilenceApplied);
	CHECK_EQ(buffer.Frames(), 14400);
	CHECK(same_frames(buffer.Data(), quiet.samples.data(), 7200, 2));
	CHECK(same_frames(buffer.Data() + 7200 * 2,
		quiet.samples.data() + (96000 - 7200) * 2, 7200, 2));

	// Empty document.
	AudioBuffer empty;
	CHECK_EQ(apply_silence_action(empty, &history, kSilenceRemoveAll,
		params), kSilenceNothingFound);

	// Shortening to longer than every pause does nothing.
	Signal m = mono_signal();
	load(buffer, m);
	params.shortenSeconds = 1.0;
	CHECK_EQ(apply_silence_action(buffer, &history, kSilenceShorten, params),
		kSilenceNothingFound);
}

static void
test_history()
{
	Signal s = mono_signal();
	AudioBuffer buffer;
	load(buffer, s);

	// A new edit after an undo drops the redo branch.
	EditHistory history;
	history.Push(buffer);
	buffer.Scale(0, buffer.Frames(), 0.5f);
	CHECK(history.Undo(buffer));
	CHECK(buffer_equals(buffer, s));
	CHECK(history.CanRedo());
	history.Push(buffer);
	buffer.Remove(0, 1000);
	CHECK(!history.CanRedo());
	CHECK(history.Undo(buffer));
	CHECK(buffer_equals(buffer, s));

	// Speed changes come back exactly, rate and all.
	history.Push(buffer);
	CHECK(buffer.ChangeSpeed(1.25));
	CHECK(buffer.Frames() != s.Frames());
	CHECK(history.Undo(buffer));
	CHECK(buffer_equals(buffer, s));

	// DropLast forgets a step that changed nothing.
	history.Clear();
	history.Push(buffer);
	history.DropLast();
	CHECK(!history.CanUndo());

	// Step and memory limits drop the oldest steps, never the newest.
	EditHistory small(3, 1 << 30);
	for (int i = 0; i < 5; i++) {
		small.Push(buffer);
		buffer.Remove(0, 1);
	}
	CHECK_EQ(small.UndoSteps(), 3);
	while (small.Undo(buffer)) {
	}
	CHECK_EQ(buffer.Frames(), s.Frames() - 2);

	EditHistory tight(32, 1024);
	load(buffer, s);
	tight.Push(buffer);
	tight.Push(buffer);
	CHECK_EQ(tight.UndoSteps(), 1);

	// Undo across a change of channel count and rate (a new file loaded
	// into the same buffer is not undoable in the app, but the snapshot
	// must carry both anyway).
	Signal st = stereo_signal();
	EditHistory h2;
	load(buffer, s);
	h2.Push(buffer);
	load(buffer, st);
	CHECK(h2.Undo(buffer));
	CHECK(buffer_equals(buffer, s));
	CHECK(h2.Redo(buffer));
	CHECK(buffer_equals(buffer, st));
}

static void
test_ranges()
{
	std::vector<FrameRange> removed;
	FrameRange a = { 0, 10 }, b = { 20, 30 }, c = { 90, 100 };
	removed.push_back(a);
	removed.push_back(b);
	removed.push_back(c);
	std::vector<FrameRange> keep = complement_ranges(100, removed);
	CHECK_EQ(keep.size(), 2);
	if (keep.size() == 2) {
		CHECK_EQ(keep[0].start, 10); CHECK_EQ(keep[0].end, 20);
		CHECK_EQ(keep[1].start, 30); CHECK_EQ(keep[1].end, 90);
	}
	CHECK_EQ(complement_ranges(100, std::vector<FrameRange>()).size(), 1);
	CHECK_EQ(total_length(removed), 30);

	// KeepRanges on a buffer, interleaved.
	std::vector<float> d;
	for (int i = 0; i < 20; i++)
		d.push_back((float)i);
	AudioBuffer buffer;
	buffer.Assign(d.data(), 10, 2, 100);
	std::vector<FrameRange> k;
	FrameRange k1 = { 2, 4 }, k2 = { 7, 10 };
	k.push_back(k1);
	k.push_back(k2);
	buffer.KeepRanges(k);
	CHECK_EQ(buffer.Frames(), 5);
	static const float kExpected[10]
		= { 4, 5, 6, 7, 14, 15, 16, 17, 18, 19 };
	CHECK(memcmp(buffer.Data(), kExpected, sizeof(kExpected)) == 0);
}


#include "edit_test.h"


int
main()
{
	test_ranges();
	test_detect_mono();
	test_detect_stereo();
	test_threshold_and_length_edges();
	test_sine_1khz();
	test_formats();
	test_wav_details();
	test_actions_mono();
	test_actions_stereo();
	test_nothing_and_everything();
	test_history();
	test_edits();

	if (sFailures > 0) {
		fprintf(stderr, "%d of %d checks FAILED\n", sFailures, sChecks);
		return 1;
	}
	printf("all %d checks passed\n", sChecks);
	return 0;
}
