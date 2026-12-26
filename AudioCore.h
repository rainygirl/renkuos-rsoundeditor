/*
 * The parts of R Sound Editor that only move samples around: the document
 * buffer, its undo history, silence detection and the edits built on it,
 * fades and normalize.
 *
 * Nothing in here touches the Haiku kits, so the unit tests in tests/ build
 * it on any host with a C++11 compiler. The application wraps AudioBuffer in
 * a lock (AudioDoc in RSoundEditor.cpp); the functions here never lock.
 *
 * Distributed under the terms of the MIT License.
 */
#ifndef AUDIO_CORE_H
#define AUDIO_CORE_H


#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <utility>
#include <vector>


// A half-open run of frames, [start, end).
struct FrameRange {
	int64_t	start;
	int64_t	end;

	int64_t	Length() const { return end - start; }
};


// Silence detection settings. The defaults suit a voice recording made with
// a laptop microphone: its noise floor sits well under -45 dBFS, the quiet
// end of speech well above it, and half a second is longer than the pauses
// inside a sentence.
static const double kDefaultSilenceThresholdDb = -45.0;
static const double kDefaultSilenceMinSeconds = 0.5;
static const double kDefaultSilenceShortenSeconds = 0.3;

struct SilenceParams {
	double	thresholdDb;
	double	minSeconds;
	double	shortenSeconds;

	SilenceParams()
		:
		thresholdDb(kDefaultSilenceThresholdDb),
		minSeconds(kDefaultSilenceMinSeconds),
		shortenSeconds(kDefaultSilenceShortenSeconds)
	{
	}
};


static inline float
db_to_linear(double db)
{
	return (float)pow(10.0, db / 20.0);
}


// Normalize: the peak level it scales to, and the range the dialog accepts.
// -1 dBFS rather than 0 leaves room for the inter-sample peaks a converter
// or a lossy encoder adds later.
static const double kDefaultNormalizeDb = -1.0;
static const double kMinNormalizeDb = -60.0;
static const double kMaxNormalizeDb = 0.0;
// A peak under this (-100 dBFS) counts as silence: scaling it up would only
// turn rounding noise into a full-scale signal.
static const float kNormalizeSilentPeak = 1e-5f;


// The shape of a fade. Both start at exactly 0 and end at exactly 1.
enum fade_shape {
	kFadeLinear = 0,	// a straight ramp
	kFadeSmooth			// a raised cosine (S-curve): gentle at both ends
};


// Gain of a fade-in at position t of [0, 1]; a fade-out uses 1 - t.
static inline double
fade_gain(fade_shape shape, double t)
{
	if (t <= 0)
		return 0;
	if (t >= 1)
		return 1;
	if (shape == kFadeSmooth)
		return 0.5 - 0.5 * cos(M_PI * t);
	return t;
}


static inline float
clamp_full_scale(float v)
{
	return v > 1.0f ? 1.0f : (v < -1.0f ? -1.0f : v);
}


static inline int64_t
seconds_to_frames(double seconds, uint32_t rate)
{
	if (seconds <= 0)
		return 0;
	return (int64_t)floor(seconds * rate + 0.5);
}


// Every run of at least minFrames frames in which no channel reaches the
// threshold: a frame is silent when |sample| < threshold on all of its
// channels. Peak rather than RMS, so a boundary is a sample boundary -- the
// first frame that is loud enough ends the run -- and a quiet click in the
// middle of a pause is not averaged away. A tone's own zero crossings are a
// handful of samples long, far below any useful minimum length.
static inline std::vector<FrameRange>
find_silences(const float* data, int64_t frames, int32_t channels,
	float threshold, int64_t minFrames)
{
	std::vector<FrameRange> result;
	if (data == NULL || frames <= 0 || channels <= 0)
		return result;
	if (minFrames < 1)
		minFrames = 1;

	int64_t runStart = -1;
	for (int64_t f = 0; f < frames; f++) {
		const float* frame = data + f * channels;
		bool silent = true;
		for (int32_t c = 0; c < channels; c++) {
			if (fabsf(frame[c]) >= threshold) {
				silent = false;
				break;
			}
		}
		if (silent) {
			if (runStart < 0)
				runStart = f;
		} else if (runStart >= 0) {
			if (f - runStart >= minFrames) {
				FrameRange range = { runStart, f };
				result.push_back(range);
			}
			runStart = -1;
		}
	}
	if (runStart >= 0 && frames - runStart >= minFrames) {
		FrameRange range = { runStart, frames };
		result.push_back(range);
	}
	return result;
}


static inline std::vector<FrameRange>
find_silences(const float* data, int64_t frames, int32_t channels,
	uint32_t rate, const SilenceParams& params)
{
	return find_silences(data, frames, channels,
		db_to_linear(params.thresholdDb),
		seconds_to_frames(params.minSeconds, rate));
}


static inline int64_t
total_length(const std::vector<FrameRange>& ranges)
{
	int64_t total = 0;
	for (size_t i = 0; i < ranges.size(); i++)
		total += ranges[i].Length();
	return total;
}


// What remains of [0, frames) once the given ranges -- sorted, not
// overlapping -- are taken out. Empty ranges are ignored.
static inline std::vector<FrameRange>
complement_ranges(int64_t frames, const std::vector<FrameRange>& removed)
{
	std::vector<FrameRange> keep;
	int64_t at = 0;
	for (size_t i = 0; i < removed.size(); i++) {
		int64_t start = removed[i].start < 0 ? 0 : removed[i].start;
		int64_t end = removed[i].end > frames ? frames : removed[i].end;
		if (end <= start)
			continue;
		if (start > at) {
			FrameRange range = { at, start };
			keep.push_back(range);
		}
		if (end > at)
			at = end;
	}
	if (at < frames) {
		FrameRange range = { at, frames };
		keep.push_back(range);
	}
	return keep;
}


enum silence_action {
	kSilenceTrimEnds = 0,	// the silence before the first sound and after
							// the last
	kSilenceRemoveAll,		// every detected silence
	kSilenceShorten			// every detected silence, down to a set length
};


// The frames an action takes out, given the detected silences. Shortening
// keeps half the target length on each side of a pause, so the sound on both
// sides keeps its own decay and attack; a silence at the very start or end
// is treated the same way.
static inline std::vector<FrameRange>
silence_removals(silence_action action, int64_t frames,
	const std::vector<FrameRange>& silences, int64_t shortenFrames)
{
	std::vector<FrameRange> removed;
	switch (action) {
		case kSilenceTrimEnds:
			for (size_t i = 0; i < silences.size(); i++) {
				if (silences[i].start == 0 || silences[i].end == frames)
					removed.push_back(silences[i]);
			}
			break;

		case kSilenceRemoveAll:
			removed = silences;
			break;

		case kSilenceShorten:
		{
			if (shortenFrames < 0)
				shortenFrames = 0;
			int64_t head = shortenFrames / 2;
			int64_t tail = shortenFrames - head;
			for (size_t i = 0; i < silences.size(); i++) {
				if (silences[i].Length() <= shortenFrames)
					continue;
				FrameRange range = { silences[i].start + head,
					silences[i].end - tail };
				removed.push_back(range);
			}
			break;
		}
	}
	return removed;
}


// A copy of the whole document, as the undo history keeps it.
struct AudioSnapshot {
	std::vector<float>	samples;
	int32_t				channels;
	uint32_t			rate;

	AudioSnapshot() : channels(1), rate(48000) {}

	int64_t	Frames() const
				{ return channels > 0
					? (int64_t)samples.size() / channels : 0; }
	size_t	Bytes() const { return samples.size() * sizeof(float); }
};


// The recording: interleaved float frames, so every edit is a plain array
// operation and nothing is quantised until the WAV is written.
class AudioBuffer {
public:
	AudioBuffer()
		:
		fData(NULL),
		fFrames(0),
		fCapacity(0),
		fChannels(1),
		fRate(48000)
	{
	}

	~AudioBuffer()
	{
		free(fData);
	}

	void Reset(int32_t channels, uint32_t rate)
	{
		free(fData);
		fData = NULL;
		fFrames = 0;
		fCapacity = 0;
		fChannels = channels > 0 ? channels : 1;
		fRate = rate;
	}

	bool Append(const float* frame)
	{
		if (fFrames >= fCapacity) {
			int64_t capacity = fCapacity == 0 ? 48000 : fCapacity * 2;
			float* grown = (float*)realloc(fData,
				capacity * fChannels * sizeof(float));
			if (grown == NULL)
				return false;
			fData = grown;
			fCapacity = capacity;
		}
		for (int32_t c = 0; c < fChannels; c++)
			fData[fFrames * fChannels + c] = frame[c];
		fFrames++;
		return true;
	}

	// Replaces the document with a copy of the given frames.
	bool Assign(const float* samples, int64_t frames, int32_t channels,
		uint32_t rate)
	{
		if (channels <= 0 || frames < 0)
			return false;
		float* data = NULL;
		if (frames > 0) {
			data = (float*)malloc(frames * channels * sizeof(float));
			if (data == NULL)
				return false;
			memcpy(data, samples, frames * channels * sizeof(float));
		}
		free(fData);
		fData = data;
		fFrames = frames;
		fCapacity = frames;
		fChannels = channels;
		fRate = rate;
		return true;
	}

	float*		Data() const { return fData; }
	int64_t		Frames() const { return fFrames; }
	int32_t		Channels() const { return fChannels; }
	uint32_t	Rate() const { return fRate; }
	double		Duration() const
					{ return fRate > 0 ? (double)fFrames / fRate : 0; }

	void Remove(int64_t from, int64_t to)
	{
		if (fData == NULL)
			return;
		if (from < 0)
			from = 0;
		if (to > fFrames)
			to = fFrames;
		if (to <= from)
			return;
		int64_t tail = fFrames - to;
		if (tail > 0) {
			memmove(fData + from * fChannels, fData + to * fChannels,
				tail * fChannels * sizeof(float));
		}
		fFrames = from + tail;
	}

	void KeepOnly(int64_t from, int64_t to)
	{
		if (to <= from)
			return;
		Remove(to, fFrames);
		Remove(0, from);
	}

	// Keeps only the given ranges (sorted, not overlapping), in one pass.
	void KeepRanges(const std::vector<FrameRange>& keep)
	{
		if (fData == NULL)
			return;
		int64_t at = 0;
		for (size_t i = 0; i < keep.size(); i++) {
			int64_t start = keep[i].start < 0 ? 0 : keep[i].start;
			int64_t end = keep[i].end > fFrames ? fFrames : keep[i].end;
			if (end <= start)
				continue;
			if (start != at) {
				memmove(fData + at * fChannels, fData + start * fChannels,
					(end - start) * fChannels * sizeof(float));
			}
			at += end - start;
		}
		fFrames = at;
	}

	void Scale(int64_t from, int64_t to, float factor)
	{
		if (fData == NULL)
			return;
		if (from < 0)
			from = 0;
		if (to > fFrames)
			to = fFrames;
		for (int64_t i = from * fChannels; i < to * fChannels; i++)
			fData[i] = clamp_full_scale(fData[i] * factor);
	}

	// Fades [from, to): a fade-in goes from silence on the first frame to
	// the unchanged signal on the last one, a fade-out the other way round.
	// Every channel of a frame gets the same gain. Returns false, changing
	// nothing, for a range of fewer than two frames.
	bool Fade(int64_t from, int64_t to, bool fadeIn, fade_shape shape)
	{
		if (fData == NULL)
			return false;
		if (from < 0)
			from = 0;
		if (to > fFrames)
			to = fFrames;
		int64_t length = to - from;
		if (length < 2)
			return false;
		for (int64_t i = 0; i < length; i++) {
			double t = (double)i / (length - 1);
			float gain = (float)fade_gain(shape, fadeIn ? t : 1.0 - t);
			float* frame = fData + (from + i) * fChannels;
			for (int32_t c = 0; c < fChannels; c++)
				frame[c] = clamp_full_scale(frame[c] * gain);
		}
		return true;
	}

	float PeakIn(int64_t from, int64_t to) const
	{
		if (fData == NULL)
			return 0;
		if (from < 0)
			from = 0;
		if (to > fFrames)
			to = fFrames;
		float peak = 0;
		for (int64_t i = from * fChannels; i < to * fChannels; i++) {
			float a = fabsf(fData[i]);
			if (a > peak)
				peak = a;
		}
		return peak;
	}

	// Resamples the whole document. Bumping the stored rate instead would be
	// cheaper, but then the edit would not survive export -- the file would
	// simply play at a different rate elsewhere. Stretching the samples keeps
	// the result self-contained.
	bool ChangeSpeed(double factor)
	{
		if (fData == NULL || fFrames < 2 || factor <= 0)
			return false;

		int64_t newFrames = (int64_t)(fFrames / factor);
		if (newFrames < 2)
			return false;

		float* out = (float*)malloc(newFrames * fChannels * sizeof(float));
		if (out == NULL)
			return false;

		for (int64_t i = 0; i < newFrames; i++) {
			double source = i * factor;
			int64_t index = (int64_t)source;
			double frac = source - index;
			if (index >= fFrames - 1) {
				index = fFrames - 2;
				frac = 1.0;
			}
			for (int32_t c = 0; c < fChannels; c++) {
				float a = fData[index * fChannels + c];
				float b = fData[(index + 1) * fChannels + c];
				out[i * fChannels + c] = (float)(a + (b - a) * frac);
			}
		}

		free(fData);
		fData = out;
		fFrames = newFrames;
		fCapacity = newFrames;
		return true;
	}

	bool TakeSnapshot(AudioSnapshot* snapshot) const
	{
		snapshot->channels = fChannels;
		snapshot->rate = fRate;
		snapshot->samples.clear();
		if (fFrames > 0) {
			snapshot->samples.assign(fData, fData + fFrames * fChannels);
		}
		return true;
	}

	bool Restore(const AudioSnapshot& snapshot)
	{
		const float* samples = snapshot.samples.empty()
			? NULL : &snapshot.samples[0];
		return Assign(samples, snapshot.Frames(), snapshot.channels,
			snapshot.rate);
	}

private:
	AudioBuffer(const AudioBuffer&);
	AudioBuffer& operator=(const AudioBuffer&);

	float*		fData;
	int64_t		fFrames;
	int64_t		fCapacity;
	int32_t		fChannels;
	uint32_t	fRate;
};


// Undo and redo as whole-document snapshots. A snapshot is a plain copy, so
// any edit -- one that moves frames, one that changes their values, one that
// resamples -- comes back exactly, and an action made of several removals is
// still one step. The cost is memory, so the history keeps at most kMaxSteps
// steps and drops the oldest once the snapshots together pass kMaxBytes;
// the newest step is always kept, however large.
class EditHistory {
public:
	static const size_t kMaxSteps = 32;
	static const size_t kMaxBytes = 256u * 1024 * 1024;

	EditHistory(size_t maxSteps = kMaxSteps, size_t maxBytes = kMaxBytes)
		:
		fMaxSteps(maxSteps),
		fMaxBytes(maxBytes)
	{
	}

	// Records the document as it is before an edit. Call it once per edit,
	// right before changing the buffer.
	bool Push(const AudioBuffer& before)
	{
		AudioSnapshot snapshot;
		before.TakeSnapshot(&snapshot);
		fUndo.push_back(AudioSnapshot());
		fUndo.back().samples.swap(snapshot.samples);
		fUndo.back().channels = snapshot.channels;
		fUndo.back().rate = snapshot.rate;
		fRedo.clear();
		_Trim();
		return true;
	}

	// Drops the step Push() just recorded, for an edit that turned out to
	// change nothing.
	void DropLast()
	{
		if (!fUndo.empty())
			fUndo.pop_back();
	}

	bool CanUndo() const { return !fUndo.empty(); }
	bool CanRedo() const { return !fRedo.empty(); }
	size_t UndoSteps() const { return fUndo.size(); }
	size_t RedoSteps() const { return fRedo.size(); }

	bool Undo(AudioBuffer& buffer)
	{
		return _Swap(fUndo, fRedo, buffer);
	}

	bool Redo(AudioBuffer& buffer)
	{
		return _Swap(fRedo, fUndo, buffer);
	}

	void Clear()
	{
		fUndo.clear();
		fRedo.clear();
	}

private:
	bool _Swap(std::vector<AudioSnapshot>& from,
		std::vector<AudioSnapshot>& to, AudioBuffer& buffer)
	{
		if (from.empty())
			return false;
		AudioSnapshot current;
		buffer.TakeSnapshot(&current);
		if (!buffer.Restore(from.back()))
			return false;
		from.pop_back();
		to.push_back(AudioSnapshot());
		to.back().samples.swap(current.samples);
		to.back().channels = current.channels;
		to.back().rate = current.rate;
		return true;
	}

	void _Trim()
	{
		while (fUndo.size() > fMaxSteps)
			fUndo.erase(fUndo.begin());
		size_t bytes = 0;
		for (size_t i = 0; i < fUndo.size(); i++)
			bytes += fUndo[i].Bytes();
		while (fUndo.size() > 1 && bytes > fMaxBytes) {
			bytes -= fUndo.front().Bytes();
			fUndo.erase(fUndo.begin());
		}
	}

	std::vector<AudioSnapshot>	fUndo;
	std::vector<AudioSnapshot>	fRedo;
	size_t						fMaxSteps;
	size_t						fMaxBytes;
};


enum silence_result {
	kSilenceApplied = 0,
	kSilenceNothingFound,	// no silence matched, or none the action touches
	kSilenceAllSilent		// the action would leave nothing; not applied
};


// Detects silence with the given settings and applies one action to the
// buffer as a single undo step. *removedFrames gets the number of frames
// taken out (0 unless applied).
static inline silence_result
apply_silence_action(AudioBuffer& buffer, EditHistory* history,
	silence_action action, const SilenceParams& params,
	int64_t* removedFrames = NULL)
{
	if (removedFrames != NULL)
		*removedFrames = 0;

	int64_t frames = buffer.Frames();
	std::vector<FrameRange> silences = find_silences(buffer.Data(), frames,
		buffer.Channels(), buffer.Rate(), params);
	std::vector<FrameRange> removed = silence_removals(action, frames,
		silences, seconds_to_frames(params.shortenSeconds, buffer.Rate()));
	int64_t count = total_length(removed);
	if (count <= 0)
		return kSilenceNothingFound;
	if (count >= frames)
		return kSilenceAllSilent;

	if (history != NULL)
		history->Push(buffer);
	buffer.KeepRanges(complement_ranges(frames, removed));
	if (removedFrames != NULL)
		*removedFrames = count;
	return kSilenceApplied;
}


// Fades [from, to) as one undo step; nothing is recorded when the range is
// too short to fade (fewer than two frames).
static inline bool
apply_fade(AudioBuffer& buffer, EditHistory* history, int64_t from,
	int64_t to, bool fadeIn, fade_shape shape)
{
	if (from < 0)
		from = 0;
	if (to > buffer.Frames())
		to = buffer.Frames();
	if (to - from < 2)
		return false;
	if (history != NULL)
		history->Push(buffer);
	return buffer.Fade(from, to, fadeIn, shape);
}


enum normalize_result {
	kNormalizeApplied = 0,
	kNormalizeSilent,		// nothing above kNormalizeSilentPeak; not applied
	kNormalizeUnchanged		// the peak is already at the target
};


// Scales [from, to) so its peak -- the loudest sample of any channel --
// reaches targetDb (clamped to kMinNormalizeDb..kMaxNormalizeDb), as one
// undo step. The channels are linked: all get the same gain, so the balance
// between them stays as it was. The result never exceeds full scale, also
// for a float file whose samples went past it. *peakBefore and *gain, when
// given, get the peak found and the gain applied.
static inline normalize_result
apply_normalize(AudioBuffer& buffer, EditHistory* history, int64_t from,
	int64_t to, double targetDb, float* peakBefore = NULL,
	double* gain = NULL)
{
	if (targetDb < kMinNormalizeDb)
		targetDb = kMinNormalizeDb;
	if (targetDb > kMaxNormalizeDb)
		targetDb = kMaxNormalizeDb;
	float peak = buffer.PeakIn(from, to);
	if (peakBefore != NULL)
		*peakBefore = peak;
	if (gain != NULL)
		*gain = 1.0;
	if (peak < kNormalizeSilentPeak)
		return kNormalizeSilent;

	double factor = pow(10.0, targetDb / 20.0) / peak;
	if (fabs(factor - 1.0) < 1e-6)
		return kNormalizeUnchanged;
	if (history != NULL)
		history->Push(buffer);
	buffer.Scale(from, to, (float)factor);
	if (gain != NULL)
		*gain = factor;
	return kNormalizeApplied;
}


#endif	// AUDIO_CORE_H
