/*
 * Reading and writing RIFF WAVE files, from and to interleaved float frames.
 *
 * Read: PCM 8-bit (unsigned), 16, 24 and 32-bit (signed), IEEE float 32 and
 * 64-bit, plain or WAVE_FORMAT_EXTENSIBLE. Files with more than two channels
 * keep their first two, since the editor works in mono or stereo. Write:
 * 16-bit PCM, which is what the editor has always exported.
 *
 * No Haiku kits here either, so tests/ can build it anywhere. All values are
 * read and written byte by byte as little-endian, whatever the host.
 *
 * Distributed under the terms of the MIT License.
 */
#ifndef WAV_FILE_H
#define WAV_FILE_H


#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <vector>


enum wav_status {
	kWavOK = 0,
	kWavNotWav,			// not a RIFF/WAVE file at all
	kWavUnsupported,	// a WAVE file in an encoding this does not read
	kWavDamaged,		// no format or data chunk, or nonsense in them
	kWavNoMemory
};


struct WavInfo {
	uint16_t	formatTag;		// 1 PCM, 3 float (the extensible subformat)
	uint16_t	fileChannels;	// as stored; the result has at most two
	uint16_t	bitsPerSample;
	uint32_t	rate;
};


static inline uint16_t
wav_u16(const uint8_t* p)
{
	return (uint16_t)(p[0] | (p[1] << 8));
}


static inline uint32_t
wav_u32(const uint8_t* p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16)
		| ((uint32_t)p[3] << 24);
}


static inline float
wav_sample(const uint8_t* p, uint16_t tag, uint16_t bits)
{
	if (tag == 3) {
		if (bits == 32) {
			uint32_t u = wav_u32(p);
			float f;
			memcpy(&f, &u, sizeof(f));
			return f;
		}
		uint64_t u = (uint64_t)wav_u32(p) | ((uint64_t)wav_u32(p + 4) << 32);
		double d;
		memcpy(&d, &u, sizeof(d));
		return (float)d;
	}
	switch (bits) {
		case 8:
			return ((int)p[0] - 128) / 128.0f;
		case 16:
			return (int16_t)wav_u16(p) / 32768.0f;
		case 24:
		{
			int32_t v = (int32_t)((uint32_t)p[0] << 8 | (uint32_t)p[1] << 16
				| (uint32_t)p[2] << 24) >> 8;
			return v / 8388608.0f;
		}
		case 32:
			return (float)((int32_t)wav_u32(p) / 2147483648.0);
	}
	return 0;
}


// Decodes a whole file held in memory. On kWavOK, *samples holds
// frames * *channels interleaved floats.
static inline wav_status
wav_decode(const uint8_t* bytes, size_t size, std::vector<float>* samples,
	int32_t* channels, WavInfo* info)
{
	if (size < 12 || memcmp(bytes, "RIFF", 4) != 0
		|| memcmp(bytes + 8, "WAVE", 4) != 0) {
		return kWavNotWav;
	}

	const uint8_t* format = NULL;
	uint32_t formatSize = 0;
	const uint8_t* data = NULL;
	size_t dataSize = 0;

	size_t at = 12;
	while (at + 8 <= size) {
		const uint8_t* chunk = bytes + at;
		size_t chunkSize = wav_u32(chunk + 4);
		size_t available = size - at - 8;
		if (memcmp(chunk, "fmt ", 4) == 0 && format == NULL) {
			if (chunkSize > available)
				return kWavDamaged;
			format = chunk + 8;
			formatSize = (uint32_t)chunkSize;
		} else if (memcmp(chunk, "data", 4) == 0 && data == NULL) {
			// A writer that never came back to fill in the size (or a file
			// cut short) leaves more claimed than there is: take what exists.
			data = chunk + 8;
			dataSize = chunkSize > available ? available : chunkSize;
		}
		if (chunkSize > available)
			break;
		at += 8 + chunkSize + (chunkSize & 1);
	}
	if (format == NULL || formatSize < 16 || data == NULL)
		return kWavDamaged;

	WavInfo local;
	WavInfo& wav = info != NULL ? *info : local;
	wav.formatTag = wav_u16(format);
	wav.fileChannels = wav_u16(format + 2);
	wav.rate = wav_u32(format + 4);
	uint16_t blockAlign = wav_u16(format + 12);
	wav.bitsPerSample = wav_u16(format + 14);

	if (wav.formatTag == 0xfffe) {
		// WAVE_FORMAT_EXTENSIBLE: the real tag is the first two bytes of the
		// subformat GUID, after cbSize, valid bits and the channel mask.
		if (formatSize < 40)
			return kWavDamaged;
		wav.formatTag = wav_u16(format + 24);
	}

	if (wav.fileChannels == 0 || wav.rate == 0)
		return kWavDamaged;
	bool pcm = wav.formatTag == 1 && (wav.bitsPerSample == 8
		|| wav.bitsPerSample == 16 || wav.bitsPerSample == 24
		|| wav.bitsPerSample == 32);
	bool real = wav.formatTag == 3
		&& (wav.bitsPerSample == 32 || wav.bitsPerSample == 64);
	if (!pcm && !real)
		return kWavUnsupported;

	uint32_t sampleBytes = wav.bitsPerSample / 8;
	if (blockAlign < sampleBytes * wav.fileChannels)
		return kWavDamaged;

	int32_t outChannels = wav.fileChannels > 2 ? 2 : wav.fileChannels;
	size_t frames = dataSize / blockAlign;
	try {
		samples->assign(frames * outChannels, 0.0f);
	} catch (...) {
		return kWavNoMemory;
	}
	for (size_t f = 0; f < frames; f++) {
		const uint8_t* frame = data + f * blockAlign;
		for (int32_t c = 0; c < outChannels; c++) {
			(*samples)[f * outChannels + c] = wav_sample(
				frame + c * sampleBytes, wav.formatTag, wav.bitsPerSample);
		}
	}
	*channels = outChannels;
	return kWavOK;
}


static inline void
wav_put16(FILE* file, uint16_t v)
{
	uint8_t b[2] = { (uint8_t)v, (uint8_t)(v >> 8) };
	fwrite(b, 1, 2, file);
}


static inline void
wav_put32(FILE* file, uint32_t v)
{
	uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16),
		(uint8_t)(v >> 24) };
	fwrite(b, 1, 4, file);
}


// Writes 16-bit PCM. Returns false if the file could not be written.
static inline bool
wav_write16(FILE* file, const float* samples, int64_t frames,
	int32_t channels, uint32_t rate)
{
	uint32_t dataBytes = (uint32_t)(frames * channels * 2);
	fwrite("RIFF", 1, 4, file);
	wav_put32(file, 36 + dataBytes);
	fwrite("WAVEfmt ", 1, 8, file);
	wav_put32(file, 16);
	wav_put16(file, 1);
	wav_put16(file, (uint16_t)channels);
	wav_put32(file, rate);
	wav_put32(file, rate * channels * 2);
	wav_put16(file, (uint16_t)(channels * 2));
	wav_put16(file, 16);
	fwrite("data", 1, 4, file);
	wav_put32(file, dataBytes);

	for (int64_t i = 0; i < frames * channels; i++) {
		float v = samples[i];
		if (v > 1.0f) v = 1.0f;
		if (v < -1.0f) v = -1.0f;
		wav_put16(file, (uint16_t)(int16_t)(v * 32767.0f));
	}
	return ferror(file) == 0;
}


#endif	// WAV_FILE_H
