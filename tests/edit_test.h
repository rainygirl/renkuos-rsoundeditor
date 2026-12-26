/*
 * Unit tests for the fades and normalize (AudioCore.h). Included by
 * silence_test.cpp, whose signal builders, WAV encoder and CHECK macros they
 * use; run with tests/run.sh.
 */


// A sine of the given amplitude, per channel, at 1 kHz.
static Signal
sine_signal(int32_t channels, uint32_t rate, int64_t frames,
	const float* amplitudes)
{
	Signal s(channels, rate);
	for (int64_t f = 0; f < frames; f++) {
		double v = sin(2 * M_PI * 1000.0 * f / rate);
		for (int32_t c = 0; c < channels; c++)
			s.samples.push_back((float)(amplitudes[c] * v));
	}
	return s;
}

static Signal
constant_signal(int32_t channels, int64_t frames, float value)
{
	Signal s(channels, 48000);
	s.samples.assign(frames * channels, value);
	return s;
}

static float
peak_of(const float* data, int64_t samples)
{
	float peak = 0;
	for (int64_t i = 0; i < samples; i++) {
		if (fabsf(data[i]) > peak)
			peak = fabsf(data[i]);
	}
	return peak;
}

static bool
near(double a, double b, double tolerance)
{
	return fabs(a - b) <= tolerance;
}

static bool
within_full_scale(const AudioBuffer& buffer)
{
	return peak_of(buffer.Data(), buffer.Frames() * buffer.Channels())
		<= 1.0f;
}


static void
test_fade_gain()
{
	const fade_shape kShapes[2] = { kFadeLinear, kFadeSmooth };
	for (int s = 0; s < 2; s++) {
		CHECK(fade_gain(kShapes[s], 0.0) == 0.0);
		CHECK(fade_gain(kShapes[s], 1.0) == 1.0);
		CHECK(fade_gain(kShapes[s], -0.5) == 0.0);
		CHECK(fade_gain(kShapes[s], 1.5) == 1.0);
		CHECK(near(fade_gain(kShapes[s], 0.5), 0.5, 1e-12));
		// rising, and the two halves mirror each other
		double last = -1;
		bool rising = true, mirrored = true;
		for (int i = 0; i <= 1000; i++) {
			double t = i / 1000.0;
			double g = fade_gain(kShapes[s], t);
			if (g < last)
				rising = false;
			last = g;
			if (!near(g + fade_gain(kShapes[s], 1.0 - t), 1.0, 1e-12))
				mirrored = false;
		}
		CHECK(rising);
		CHECK(mirrored);
	}
	// The S-curve starts flatter than the straight line.
	CHECK(fade_gain(kFadeSmooth, 0.1) < fade_gain(kFadeLinear, 0.1));
	CHECK(fade_gain(kFadeSmooth, 0.9) > fade_gain(kFadeLinear, 0.9));
}


static void
test_fade_whole()
{
	// 101 frames of 0.5, mono: the linear ramp lands on round numbers.
	Signal s = constant_signal(1, 101, 0.5f);
	AudioBuffer buffer;
	EditHistory history;

	load(buffer, s);
	CHECK(apply_fade(buffer, &history, 0, buffer.Frames(), true,
		kFadeLinear));
	const float* d = buffer.Data();
	CHECK(d[0] == 0.0f);
	CHECK(d[100] == 0.5f);
	CHECK(near(d[50], 0.25, 1e-7));
	CHECK(near(d[10], 0.05, 1e-7));
	bool rising = true;
	for (int i = 1; i <= 100; i++) {
		if (d[i] < d[i - 1])
			rising = false;
	}
	CHECK(rising);
	CHECK_EQ(history.UndoSteps(), 1);
	CHECK(history.Undo(buffer));
	CHECK(buffer_equals(buffer, s));

	CHECK(apply_fade(buffer, &history, 0, buffer.Frames(), false,
		kFadeLinear));
	d = buffer.Data();
	CHECK(d[0] == 0.5f);
	CHECK(d[100] == 0.0f);
	CHECK(near(d[50], 0.25, 1e-7));
	CHECK(near(d[90], 0.05, 1e-7));
	CHECK(history.Undo(buffer));
	CHECK(buffer_equals(buffer, s));
	CHECK(history.Redo(buffer));
	CHECK(buffer.Data()[100] == 0.0f);

	// S-curve: same endpoints, half way at the middle.
	load(buffer, s);
	CHECK(apply_fade(buffer, &history, 0, buffer.Frames(), true,
		kFadeSmooth));
	d = buffer.Data();
	CHECK(d[0] == 0.0f);
	CHECK(d[100] == 0.5f);
	CHECK(near(d[50], 0.25, 1e-7));
	CHECK(d[10] < 0.05f);
	load(buffer, s);
	CHECK(apply_fade(buffer, &history, 0, buffer.Frames(), false,
		kFadeSmooth));
	CHECK(buffer.Data()[0] == 0.5f);
	CHECK(buffer.Data()[100] == 0.0f);
}


static void
test_fade_range_and_channels()
{
	// Stereo, channels at different levels: a fade inside [1000, 3001)
	// leaves everything outside it bit-exact and gives both channels of a
	// frame the same gain.
	float amps[2] = { 0.8f, 0.2f };
	Signal s = sine_signal(2, 48000, 4800, amps);
	AudioBuffer buffer;
	EditHistory history;
	load(buffer, s);
	CHECK(apply_fade(buffer, &history, 1000, 3001, true, kFadeLinear));
	const float* d = buffer.Data();
	CHECK(same_frames(d, s.samples.data(), 1000, 2));
	CHECK(same_frames(d + 3001 * 2, s.samples.data() + 3001 * 2,
		4800 - 3001, 2));
	CHECK(d[1000 * 2] == 0.0f && d[1000 * 2 + 1] == 0.0f);
	CHECK(d[3000 * 2] == s.samples[3000 * 2]);
	CHECK(d[3000 * 2 + 1] == s.samples[3000 * 2 + 1]);
	bool linked = true, exact = true;
	for (int64_t f = 1000; f < 3001; f++) {
		double gain = (double)(f - 1000) / 2000;
		for (int c = 0; c < 2; c++) {
			double expected = s.samples[f * 2 + c] * (float)gain;
			if (!near(d[f * 2 + c], expected, 1e-6))
				exact = false;
		}
		// the same gain on both: L/R keeps its 4:1 ratio
		if (fabsf(d[f * 2 + 1]) > 1e-4f
			&& !near(d[f * 2] / d[f * 2 + 1], 4.0, 1e-3))
			linked = false;
	}
	CHECK(exact);
	CHECK(linked);

	// Fewer than two frames: nothing to fade, nothing recorded.
	history.Clear();
	load(buffer, s);
	CHECK(!apply_fade(buffer, &history, 10, 11, true, kFadeLinear));
	CHECK(!apply_fade(buffer, &history, 10, 10, false, kFadeLinear));
	CHECK(!apply_fade(buffer, &history, 4800, 5000, false, kFadeLinear));
	CHECK(buffer_equals(buffer, s));
	CHECK_EQ(history.UndoSteps(), 0);
	AudioBuffer empty;
	CHECK(!apply_fade(empty, &history, 0, 100, true, kFadeLinear));

	// A range past the end is clamped to the end; that frame ends at 0.
	CHECK(apply_fade(buffer, &history, 4000, 99999, false, kFadeLinear));
	CHECK(buffer.Data()[4799 * 2] == 0.0f);
	CHECK(buffer.Data()[4000 * 2] == s.samples[4000 * 2]);

	// Samples past full scale (a float file can have them) are clamped.
	Signal hot = constant_signal(2, 50, 1.8f);
	load(buffer, hot);
	CHECK(apply_fade(buffer, &history, 0, 50, true, kFadeSmooth));
	CHECK(within_full_scale(buffer));
	CHECK(buffer.Data()[0] == 0.0f);
	CHECK(buffer.Data()[49 * 2] == 1.0f);
}


static void
test_normalize()
{
	const float kTarget = db_to_linear(-1.0);
	float amps[2] = { 0.1f, 0.025f };
	Signal quiet = sine_signal(2, 44100, 44100, amps);
	AudioBuffer buffer;
	EditHistory history;
	float before = 0;
	double gain = 0;

	// The whole sound: the louder channel reaches -1 dBFS, the other keeps
	// its 12 dB distance (linked, not per channel).
	load(buffer, quiet);
	CHECK_EQ(apply_normalize(buffer, &history, 0, buffer.Frames(),
		kDefaultNormalizeDb, &before, &gain), kNormalizeApplied);
	CHECK(near(before, 0.1, 1e-6));
	CHECK(near(gain * before, kTarget, 1e-6));
	float left = 0, right = 0;
	for (int64_t f = 0; f < buffer.Frames(); f++) {
		left = fmaxf(left, fabsf(buffer.Data()[f * 2]));
		right = fmaxf(right, fabsf(buffer.Data()[f * 2 + 1]));
	}
	CHECK(near(left, kTarget, 1e-6));
	CHECK(near(left / right, 4.0, 1e-4));
	CHECK(within_full_scale(buffer));
	CHECK(history.Undo(buffer));
	CHECK(buffer_equals(buffer, quiet));

	// Again at the target: nothing to do, no undo step.
	CHECK_EQ(apply_normalize(buffer, &history, 0, buffer.Frames(),
		kDefaultNormalizeDb), kNormalizeApplied);
	size_t steps = history.UndoSteps();
	CHECK_EQ(apply_normalize(buffer, &history, 0, buffer.Frames(),
		kDefaultNormalizeDb), kNormalizeUnchanged);
	CHECK_EQ(history.UndoSteps(), steps);

	// A range: only it is scaled, to its own peak.
	load(buffer, quiet);
	CHECK_EQ(apply_normalize(buffer, &history, 1000, 2000, -6.0),
		kNormalizeApplied);
	CHECK(near(buffer.PeakIn(1000, 2000), db_to_linear(-6.0), 1e-6));
	CHECK(same_frames(buffer.Data(), quiet.samples.data(), 1000, 2));
	CHECK(same_frames(buffer.Data() + 2000 * 2,
		quiet.samples.data() + 2000 * 2, buffer.Frames() - 2000, 2));

	// 0 dBFS lands on full scale and never past it; past the limit is
	// clamped to 0 dBFS, and below the floor to -60 dBFS.
	load(buffer, quiet);
	apply_normalize(buffer, &history, 0, buffer.Frames(), 0.0);
	CHECK(buffer.PeakIn(0, buffer.Frames()) <= 1.0f);
	CHECK(near(buffer.PeakIn(0, buffer.Frames()), 1.0, 1e-6));
	load(buffer, quiet);
	apply_normalize(buffer, &history, 0, buffer.Frames(), 12.0);
	CHECK(buffer.PeakIn(0, buffer.Frames()) <= 1.0f);
	CHECK(near(buffer.PeakIn(0, buffer.Frames()), 1.0, 1e-6));
	load(buffer, quiet);
	apply_normalize(buffer, &history, 0, buffer.Frames(), -200.0);
	CHECK(near(buffer.PeakIn(0, buffer.Frames()), db_to_linear(-60), 1e-8));

	// Too loud (a float file past full scale) comes down to the target.
	float hotAmps[1] = { 1.8f };
	Signal hot = sine_signal(1, 48000, 4800, hotAmps);
	load(buffer, hot);
	CHECK_EQ(apply_normalize(buffer, &history, 0, buffer.Frames(),
		kDefaultNormalizeDb, &before, &gain), kNormalizeApplied);
	CHECK(gain < 1.0);
	CHECK(near(buffer.PeakIn(0, buffer.Frames()), kTarget, 1e-6));

	// Silence, digital or under -100 dBFS: refused, no undo step.
	history.Clear();
	Signal zero = constant_signal(2, 1000, 0.0f);
	load(buffer, zero);
	CHECK_EQ(apply_normalize(buffer, &history, 0, buffer.Frames(),
		kDefaultNormalizeDb), kNormalizeSilent);
	Signal faint = constant_signal(1, 1000, 5e-6f);
	load(buffer, faint);
	CHECK_EQ(apply_normalize(buffer, &history, 0, buffer.Frames(),
		kDefaultNormalizeDb), kNormalizeSilent);
	CHECK(buffer_equals(buffer, faint));
	CHECK_EQ(history.UndoSteps(), 0);
	AudioBuffer empty;
	CHECK_EQ(apply_normalize(empty, &history, 0, 0, kDefaultNormalizeDb),
		kNormalizeSilent);
}


// Every format the app reads: decode a quiet sine, normalize, fade in and
// out, write the 16-bit WAV the app saves, read it back.
static void
test_edit_formats()
{
	struct Format { uint16_t tag, bits; const char* name; };
	static const Format kFormats[] = {
		{ 1, 8, "PCM u8" }, { 1, 16, "PCM s16" }, { 1, 24, "PCM s24" },
		{ 1, 32, "PCM s32" }, { 3, 32, "float32" }, { 3, 64, "float64" }
	};
	const float kTarget = db_to_linear(-1.0);
	for (size_t i = 0; i < sizeof(kFormats) / sizeof(kFormats[0]); i++) {
		const Format& fm = kFormats[i];
		for (int32_t channels = 1; channels <= 2; channels++) {
			float amps[2] = { 0.1f, 0.05f };
			Signal s = sine_signal(channels, 48000, 9600, amps);
			std::vector<uint8_t> bytes = encode_wav(s, fm.tag, fm.bits, false);
			std::vector<float> samples;
			int32_t got = 0;
			CHECK_EQ(wav_decode(bytes.data(), bytes.size(), &samples, &got,
				NULL), kWavOK);
			CHECK_EQ(got, channels);
			if (got != channels)
				continue;

			AudioBuffer buffer;
			EditHistory history;
			buffer.Assign(samples.data(), (int64_t)samples.size() / channels,
				channels, 48000);
			int64_t frames = buffer.Frames();
			CHECK_EQ(apply_normalize(buffer, &history, 0, frames,
				kDefaultNormalizeDb), kNormalizeApplied);
			bool ok = near(buffer.PeakIn(0, frames), kTarget, 1e-6);
			CHECK(apply_fade(buffer, &history, 0, 2400, true, kFadeLinear));
			CHECK(apply_fade(buffer, &history, frames - 2400, frames, false,
				kFadeSmooth));
			ok = ok && within_full_scale(buffer);
			for (int32_t c = 0; c < channels; c++) {
				ok = ok && buffer.Data()[c] == 0.0f
					&& buffer.Data()[(frames - 1) * channels + c] == 0.0f;
			}

			FILE* file = tmpfile();
			CHECK(file != NULL);
			if (file == NULL)
				continue;
			CHECK(wav_write16(file, buffer.Data(), frames, channels, 48000));
			std::vector<uint8_t> saved((size_t)ftell(file));
			rewind(file);
			CHECK_EQ(fread(saved.data(), 1, saved.size(), file),
				saved.size());
			fclose(file);
			std::vector<float> back;
			CHECK_EQ(wav_decode(saved.data(), saved.size(), &back, &got,
				NULL), kWavOK);
			CHECK_EQ((int64_t)back.size(), frames * channels);
			// 16-bit: within two steps of -1 dBFS (the writer scales by
			// 32767 and truncates, the reader divides by 32768), and never
			// at or past full scale
			float peak = peak_of(back.data(), (int64_t)back.size());
			ok = ok && near(peak, kTarget, 2.0 / 32767) && peak < 1.0f;
			for (int32_t c = 0; c < channels && back.size() > 0; c++) {
				ok = ok && back[c] == 0.0f
					&& back[(frames - 1) * channels + c] == 0.0f;
			}
			CHECK(ok);
			if (!ok) {
				fprintf(stderr, "  (%s, %d ch: saved peak %.6f)\n", fm.name,
					(int)channels, peak);
			}

			// Undo both fades and the normalize: back to what was decoded.
			while (history.Undo(buffer)) {
			}
			CHECK(memcmp(buffer.Data(), samples.data(),
				samples.size() * sizeof(float)) == 0);
		}
	}
}


static void
test_edits()
{
	test_fade_gain();
	test_fade_whole();
	test_fade_range_and_channels();
	test_normalize();
	test_edit_formats();
}
