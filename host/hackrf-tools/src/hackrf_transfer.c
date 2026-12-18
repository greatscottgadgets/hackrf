/*
 * Copyright 2012-2022 Great Scott Gadgets <info@greatscottgadgets.com>
 * Copyright 2012 Jared Boone <jared@sharebrained.com>
 * Copyright 2013-2014 Benjamin Vernoux <titanmkd@gmail.com>
 *
 * This file is part of HackRF.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2, or (at your option)
 * any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; see the file COPYING.  If not, write to
 * the Free Software Foundation, Inc., 51 Franklin Street,
 * Boston, MA 02110-1301, USA.
 */

#define _FILE_OFFSET_BITS 64

#include <hackrf.h>
#include "radio_limits.h"
#include "radio_registers.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <getopt.h>
#include <time.h>
#include <math.h>

#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <errno.h>
#include <inttypes.h>

#ifdef _WIN32
	#include <windows.h>

	#ifdef _MSC_VER
		#include <intrin.h>

		#ifdef _WIN64
typedef int64_t ssize_t;
		#else
typedef int32_t ssize_t;
		#endif

		#define strtoull _strtoui64
		#define snprintf _snprintf

int gettimeofday(struct timeval* tv, void* ignored)
{
	FILETIME ft;
	unsigned __int64 tmp = 0;
	if (NULL != tv) {
		GetSystemTimeAsFileTime(&ft);
		tmp |= ft.dwHighDateTime;
		tmp <<= 32;
		tmp |= ft.dwLowDateTime;
		tmp /= 10;
		tmp -= 11644473600000000Ui64;
		tv->tv_sec = (long) (tmp / 1000000UL);
		tv->tv_usec = (long) (tmp % 1000000UL);
	}
	return 0;
}

	#endif
#endif

#if defined(__GNUC__)
	#include <unistd.h>
	#include <sys/time.h>
#endif

#include <signal.h>

#define FD_BUFFER_SIZE (8 * 1024)

#define FREQ_ONE_MHZ (1000000ll)

#define DEFAULT_FREQ_HZ                   (900000000ll)  /* 900MHz */
#define DEFAULT_LO_HZ                     (1000000000ll) /* 1GHz */
#define DEFAULT_SAMPLE_RATE_HZ            (10000000)     /* 10MHz default sample rate */
#define DEFAULT_BASEBAND_FILTER_BANDWIDTH (5000000)      /* 5MHz default */

#define SAMPLES_TO_XFER_MAX (0x8000000000000000ull) /* Max value */

typedef enum {
	TRANSCEIVER_MODE_OFF = 0,
	TRANSCEIVER_MODE_RX = 1,
	TRANSCEIVER_MODE_TX = 2,
	TRANSCEIVER_MODE_SS = 3,
} transceiver_mode_t;

typedef enum {
	HW_SYNC_MODE_OFF = 0,
	HW_SYNC_MODE_ON = 1,
} hw_sync_mode_t;

typedef struct {
	uint64_t m0_total;
	uint64_t m4_total;
} stats_t;

/* WAVE or RIFF WAVE file format containing IQ 2x8bits data for HackRF compatible with SDR# Wav IQ file */
typedef struct {
	char groupID[4];  /* 'RIFF' */
	uint32_t size;    /* File size + 8bytes */
	char riffType[4]; /* 'WAVE'*/
} t_WAVRIFF_hdr;

#define FormatID \
	"fmt " /* chunkID for Format Chunk. NOTE: There is a space at the end of this ID. */

typedef struct {
	char chunkID[4];           /* 'fmt ' */
	uint32_t chunkSize;        /* 16 fixed */
	uint16_t wFormatTag;       /* 1 fixed */
	uint16_t wChannels;        /* 2 fixed */
	uint32_t dwSamplesPerSec;  /* Freq Hz sampling */
	uint32_t dwAvgBytesPerSec; /* Freq Hz sampling x 2 */
	uint16_t wBlockAlign;      /* 2 fixed */
	uint16_t wBitsPerSample;   /* 8 fixed */
} t_FormatChunk;

typedef struct {
	char chunkID[4];    /* 'data' */
	uint32_t chunkSize; /* Size of data in bytes */

	/* Samples I(8bits) then Q(8bits), I, Q ... */
} t_DataChunk;

typedef struct {
	t_WAVRIFF_hdr hdr;
	t_FormatChunk fmt_chunk;
	t_DataChunk data_chunk;
} t_wav_file_hdr;

t_wav_file_hdr wave_file_hdr = {
	/* t_WAVRIFF_hdr */
	{/* groupID */
	 {'R', 'I', 'F', 'F'},
	 0, /* size to update later */
	 {'W', 'A', 'V', 'E'}},
	/* t_FormatChunk */
	{
		/* char chunkID[4]; */
		{'f', 'm', 't', ' '},
		16, /* uint32_t chunkSize; */
		1,  /* uint16_t wFormatTag; 1 fixed */
		2,  /* uint16_t wChannels; 2 fixed */
		0,  /* uint32_t dwSamplesPerSec; Freq Hz sampling to update later */
		0,  /* uint32_t dwAvgBytesPerSec; Freq Hz sampling x 2 to update later */
		2,  /* uint16_t wBlockAlign; 2 fixed */
		8,  /* uint16_t wBitsPerSample; 8 fixed */
	},
	/* t_DataChunk */
	{
		/* char chunkID[4]; */
		{'d', 'a', 't', 'a'},
		0, /* uint32_t chunkSize; to update later */
	}};

static transceiver_mode_t transceiver_mode = TRANSCEIVER_MODE_RX;

#define U64TOA_MAX_DIGIT (31)

typedef struct {
	char data[U64TOA_MAX_DIGIT + 1];
} t_u64toa;

t_u64toa ascii_u64_data[4];

typedef struct {
	char data[U64TOA_MAX_DIGIT + 1];
} t_fp64toa;

t_fp64toa ascii_fp64_data[4];

static float TimevalDiff(const struct timeval* a, const struct timeval* b)
{
	return (a->tv_sec - b->tv_sec) + 1e-6f * (a->tv_usec - b->tv_usec);
}

// Return the number of bytes used to serialize an IQ Sample for the given radio configuration mode.
static uint8_t bytes_per_sample(const enum radio_config_mode mode)
{
	switch (mode) {
	case RADIO_CONFIG_EXT_PRECISION_RX:
	case RADIO_CONFIG_EXT_PRECISION_TX:
		// 32 bits, 4 bytes per IQ sample
		return 4;
	case RADIO_CONFIG_HALF_PRECISION:
		// 8 bits, 1 byte per IQ sample
		return 1;
	case RADIO_CONFIG_STANDARD:
	default:
		// 16 bits, 2 bytes per IQ sample
		return 2;
	}

	return 2;
}

// Return the effective number of bits (ENOB) per sample for the given configuration mode and resample factor.
static double calculate_enob_per_sample(
	const enum radio_config_mode mode,
	const uint32_t resample_rate)
{
	switch (mode) {
	case RADIO_CONFIG_EXT_PRECISION_RX:
	case RADIO_CONFIG_EXT_PRECISION_TX:
		return 8.0 + (10.0 * log10(64) / 6.02);
	case RADIO_CONFIG_HALF_PRECISION:
		return 4.0;
	case RADIO_CONFIG_STANDARD:
	default:
		return 8.0;
	}
	return 8;
}

static double calculate_full_scale_ratio(
	uint64_t stream_power_now,
	uint64_t sample_count_now,
	enum radio_config_mode mode,
	uint32_t resample_rate)
{
	const double enob = calculate_enob_per_sample(mode, resample_rate);
	const double full_scale = (powf(2.0, enob) / 2.0) - 1.0;
	double full_scale_ratio =
		(double) stream_power_now / (sample_count_now * 2 * full_scale * full_scale);
	return full_scale_ratio;
}

/**
 * (x * y) / z
 */
static uint64_t muldiv_fp64(uint64_t x, uint64_t y, uint64_t z)
{
#ifdef _MSC_VER
	uint64_t hi;
	uint64_t lo;
	uint64_t remainder;
	lo = _umul128(x, y, &hi);
	return _udiv128(hi, lo, z, &remainder);
#else
	return (uint64_t) (((__uint128_t) x * (__uint128_t) y) / z);
#endif
}

static uint64_t double_to_fp(double input, uint8_t Qn)
{
	return (uint64_t) round(input * (1ULL << Qn));
}

int parse_u64(char* s, uint64_t* const value)
{
	uint_fast8_t base = 10;
	char* s_end;
	uint64_t u64_value;

	if (strlen(s) > 2) {
		if (s[0] == '0') {
			if ((s[1] == 'x') || (s[1] == 'X')) {
				base = 16;
				s += 2;
			} else if ((s[1] == 'b') || (s[1] == 'B')) {
				base = 2;
				s += 2;
			}
		}
	}

	s_end = s;
	u64_value = strtoull(s, &s_end, base);
	if ((s != s_end) && (*s_end == 0)) {
		*value = u64_value;
		return HACKRF_SUCCESS;
	} else {
		return HACKRF_ERROR_INVALID_PARAM;
	}
}

int parse_u32(char* s, uint32_t* const value)
{
	uint_fast8_t base = 10;
	char* s_end;
	uint64_t ulong_value;

	if (strlen(s) > 2) {
		if (s[0] == '0') {
			if ((s[1] == 'x') || (s[1] == 'X')) {
				base = 16;
				s += 2;
			} else if ((s[1] == 'b') || (s[1] == 'B')) {
				base = 2;
				s += 2;
			}
		}
	}

	s_end = s;
	ulong_value = strtoul(s, &s_end, base);
	if ((s != s_end) && (*s_end == 0)) {
		*value = (uint32_t) ulong_value;
		return HACKRF_SUCCESS;
	} else {
		return HACKRF_ERROR_INVALID_PARAM;
	}
}

int parse_double(char* optarg, double* value)
{
	char* endptr;
	*value = strtod(optarg, &endptr);
	if (optarg == endptr) {
		return HACKRF_ERROR_INVALID_PARAM;
	}
	return HACKRF_SUCCESS;
}

int parse_frequency_u32(char* optarg, uint32_t* value)
{
	char* endptr;
	*value = (uint32_t) strtod(optarg, &endptr);
	if (optarg == endptr) {
		return HACKRF_ERROR_INVALID_PARAM;
	}
	return HACKRF_SUCCESS;
}

/**
 * Expand a string in scientific notation to standard form.
 */
static int expand_notation(const char* src, char* dst)
{
	// validate input
	char* endptr;
	strtod(src, &endptr);
	if (endptr == src || *endptr != '\0') {
		return HACKRF_ERROR_INVALID_PARAM;
	}

	// tokenize input
	const char* token_sign = (*src == '-') ? src : NULL;
	const char* token_int = (*src == '+' || *src == '-') ? src + 1 : src;
	const char* token_dec = strchr(token_int, '.');
	const char* token_exp = strpbrk(token_int, "eE");
	const char* end_src = src + strlen(src);
	const char* end_int = token_dec ? token_dec : (token_exp ? token_exp : end_src);
	const char* end_dec = token_exp ? token_exp : end_src;

	// calculate positions
	int len_int = end_int - token_int;
	int len_dec = token_dec ? (end_dec - token_dec - 1) : 0;
	int mag = token_exp ? atoi(token_exp + 1) : 0;
	int pos_dec = len_int + mag;
	int start = (pos_dec <= 0) ? (start = pos_dec - 1) : 0;
	int finish = (pos_dec > len_int + len_dec) ? pos_dec : (len_int + len_dec);

	// expand input
	char* out = dst;
	if (token_sign) {
		*out++ = '-';
	}
	int i;
	for (i = start; i < finish; i++) {
		if (i == pos_dec) {
			*out++ = '.';
		}
		if (i < 0) {
			*out++ = '0';
		} else if (i < len_int) {
			*out++ = token_int[i];
		} else if (i < len_int + len_dec) {
			*out++ = token_dec[1 + i - len_int];
		} else {
			*out++ = '0';
		}
	}
	*out = '\0';

	return HACKRF_SUCCESS;
}

int parse_frequency_fp(char* optarg, fp_40_24_t* value)
{
	char buf[64];
	if (expand_notation(optarg, buf) != HACKRF_SUCCESS) {
		return HACKRF_ERROR_INVALID_PARAM;
	}
	return hackrf_str_to_fp64(24, buf, value);
}

int parse_sample_rate_fp(char* optarg, fp_28_36_t* value)
{
	char buf[64];
	if (expand_notation(optarg, buf) != HACKRF_SUCCESS) {
		return HACKRF_ERROR_INVALID_PARAM;
	}
	return hackrf_str_to_fp64(36, buf, value);
}

static char* stringrev(char* str)
{
	char *p1, *p2;

	if (!str || !*str)
		return str;

	for (p1 = str, p2 = str + strlen(str) - 1; p2 > p1; ++p1, --p2) {
		*p1 ^= *p2;
		*p2 ^= *p1;
		*p1 ^= *p2;
	}
	return str;
}

char* u64toa(uint64_t val, t_u64toa* str)
{
#define BASE (10ull) /* Base10 by default */
	uint64_t sum;
	int pos;
	int digit;
	int max_len;
	char* res;

	sum = val;
	max_len = U64TOA_MAX_DIGIT;
	pos = 0;

	do {
		digit = (sum % BASE);
		str->data[pos] = digit + '0';
		pos++;

		sum /= BASE;
	} while ((sum > 0) && (pos < max_len));

	if ((pos == max_len) && (sum > 0))
		return NULL;

	str->data[pos] = '\0';
	res = stringrev(str->data);

	return res;
}

char* fp64toa(uint8_t Qn, uint64_t value, t_fp64toa* str)
{
	uint64_t mask = (1ULL << Qn) - 1;
	uint64_t m = value >> Qn;
	uint64_t n = (Qn == 0) ? 0 : value & mask;
	uint8_t precision = ceil((double) Qn * log10(2.0));

	// format integer component
	char* p = str->data;
	p += sprintf(p, "%" PRIu64, m);

	if (precision == 0 || n == 0) {
		*p = '\0';
		return str->data;
	}
	*p++ = '.';

	// format fractional component
	uint8_t i;
	for (i = 0; i < precision; i++) {
		n *= 10;
		char c = '0' + (n >> Qn);
		*p++ = c;
		n &= mask;
	}

	// trim trailing zeros
	while (p > str->data && p[-1] == '0') {
		--p;
	}
	*p = '\0';

	return str->data;
}

char* frequency_fp64toa(uint64_t value, t_fp64toa* str)
{
	return fp64toa(24, value, str);
}

char* sample_rate_fp64toa(uint64_t value, t_fp64toa* str)
{
	return fp64toa(36, value, str);
}

static volatile bool do_exit = false;
static volatile bool interrupted = false;
static volatile bool tx_complete = false;
static volatile bool flush_complete = false;
#ifdef _WIN32
static HANDLE interrupt_handle;
#endif

FILE* file = NULL;
volatile uint32_t byte_count = 0;

bool signalsource = false;
uint32_t amplitude = 0;

bool hw_sync = false;

bool receive = false;
bool receive_wav = false;
uint64_t stream_size = 0;
uint32_t stream_head = 0;
uint32_t stream_tail = 0;
uint32_t stream_drop = 0;
uint8_t* stream_buf = NULL;

/* sum of power of all samples, reset on the periodic report */
volatile uint64_t stream_power = 0;

bool transmit = false;
struct timeval time_start;
struct timeval t_start;

bool automatic_tuning = false;
fp_40_24_t freq_fp_hz;

bool if_freq = false;
fp_40_24_t if_freq_fp_hz;

bool lo_freq = false;
fp_40_24_t lo_freq_fp_hz = FREQ_FP(DEFAULT_LO_HZ);

bool image_reject = false;
uint32_t image_reject_selection;

bool amp = false;
uint32_t amp_enable;

bool antenna = false;
uint32_t antenna_enable;

bool sample_rate = false;
fp_28_36_t sample_rate_fp_hz;

bool force_ranges = false;

bool limit_num_samples = false;
uint64_t samples_to_xfer = 0;
size_t bytes_to_xfer = 0;

bool display_stats = false;

bool baseband_filter_bw = false;
uint32_t baseband_filter_bw_hz = 0;

bool repeat = false;

bool crystal_correct = false;
double crystal_correct_ppm;

int requested_mode_count = 0;

static enum radio_config_mode config_mode = RADIO_CONFIG_STANDARD;

uint32_t resample_rate = 0;

void stop_main_loop(void)
{
	do_exit = true;
#ifdef _WIN32
	SetEvent(interrupt_handle);
#else
	kill(getpid(), SIGALRM);
#endif
}

int rx_callback(hackrf_transfer* transfer)
{
	size_t bytes_to_write;
	size_t bytes_written;
	unsigned int i;

	if (file == NULL) {
		stop_main_loop();
		return -1;
	}

	/* Accumulate power (magnitude squared). */
	bytes_to_write = transfer->valid_length;
	uint64_t sum = 0;
	switch (transfer->buffer_shape) {
	case 16:
		int16_t* buffer = (int16_t*) transfer->buffer;
		for (i = 0; i < bytes_to_write / 2; i++) {
			int16_t value = buffer[i];
			sum += value * value;
		}
		break;
	case 4:
		for (i = 0; i < bytes_to_write; i++) {
			// Lower 4 bits are I, upper 4 bits are Q
			int8_t value_i = (int8_t) (transfer->buffer[i] << 4) >> 4;
			int8_t value_q = (int8_t) transfer->buffer[i] >> 4;
			sum += (value_i * value_i) + (value_q * value_q);
		}
		break;
	default:
		for (i = 0; i < bytes_to_write; i++) {
			int8_t value = transfer->buffer[i];
			sum += value * value;
		}
		break;
	}

	/* Update both running totals at approximately the same time. */
	byte_count += transfer->valid_length;
	stream_power += sum;

	if (limit_num_samples) {
		if (bytes_to_write >= bytes_to_xfer) {
			bytes_to_write = bytes_to_xfer;
		}
		bytes_to_xfer -= bytes_to_write;
	}

	if (receive_wav) {
		/* convert .wav contents from signed to unsigned */
		for (i = 0; i < bytes_to_write; i++) {
			transfer->buffer[i] ^= (uint8_t) 0x80;
		}
	}

	if (stream_size == 0) {
		bytes_written = fwrite(transfer->buffer, 1, bytes_to_write, file);
		if ((bytes_written != bytes_to_write) ||
		    (limit_num_samples && (bytes_to_xfer == 0))) {
			stop_main_loop();
			return -1;
		} else {
			return 0;
		}
	}

#ifndef _WIN32
	if ((stream_size - 1 + stream_head - stream_tail) % stream_size <
	    bytes_to_write) {
		stream_drop++;
	} else {
		if (stream_tail + bytes_to_write <= stream_size) {
			memcpy(stream_buf + stream_tail,
			       transfer->buffer,
			       bytes_to_write);
		} else {
			memcpy(stream_buf + stream_tail,
			       transfer->buffer,
			       (stream_size - stream_tail));
			memcpy(stream_buf,
			       transfer->buffer + (stream_size - stream_tail),
			       bytes_to_write - (stream_size - stream_tail));
		};
		__atomic_store_n(
			&stream_tail,
			(stream_tail + bytes_to_write) % stream_size,
			__ATOMIC_RELEASE);
	}
#endif
	return 0;
}

int tx_callback(hackrf_transfer* transfer)
{
	size_t bytes_to_read;
	size_t bytes_read;
	unsigned int i;

	/* Check we have a valid source of samples. */
	if (file == NULL && transceiver_mode != TRANSCEIVER_MODE_SS) {
		stop_main_loop();
		return -1;
	}

	/* If the last data was already buffered, stop. */
	if (tx_complete) {
		return -1;
	}

	/* Determine how many bytes we need to put in the buffer. */
	bytes_to_read = transfer->buffer_length;
	if (limit_num_samples) {
		if (bytes_to_read >= bytes_to_xfer) {
			bytes_to_read = bytes_to_xfer;
		}
		bytes_to_xfer -= bytes_to_read;
	}

	/* Fill the buffer. */
	if (file == NULL) {
		/* Transmit continuous wave with specific amplitude */
		switch (transfer->buffer_shape) {
		case 16:
			int16_t* buffer = (int16_t*) transfer->buffer;
			for (i = 0; i < bytes_to_read / 2; i += 2) {
				buffer[i] = (int16_t) amplitude;
				buffer[i + 1] = 0;
			}
			break;
		case 4:
			// Lower 4 bits are I, upper 4 bits are Q
			// int8_t packed = (int8_t)(((high & 0x0F) << 4) | (low & 0x0F));
			int8_t packed = PACK_CS4(amplitude, 0);
			for (i = 0; i < bytes_to_read; i++) {
				transfer->buffer[i] = packed;
			}
			break;
		default:
			for (i = 0; i < bytes_to_read; i += 2) {
				transfer->buffer[i] = (int8_t) amplitude;
				transfer->buffer[i + 1] = 0;
			}
			break;
		}
		bytes_read = bytes_to_read;
		//fprintf(stderr, "bytes_read: %u  bytes_to_read: %u  amplitude: %u\n", bytes_read, bytes_to_read, amplitude);
	} else {
		/* Read samples from file. */
		bytes_read = fread(transfer->buffer, 1, bytes_to_read, file);

		/* If no more bytes, error or file empty, terminate. */
		if (bytes_read == 0) {
			/* Report any error. */
			if (ferror(file)) {
				fprintf(stderr, "Could not read input file.\n");
				stop_main_loop();
				return -1;
			}
			if (ftell(file) < 1) {
				stop_main_loop();
				return -1;
			}
		}
	}

	//fprintf(stderr, "bytes_read: %u  bytes_to_read: %u\n", bytes_read, bytes_to_read);
	/*int16_t* buffer = NULL;
	uint64_t sum = 0;
	switch (transfer->buffer_shape) {
	case 16:
		buffer = (int16_t*) transfer->buffer;
		for (i = 0; i < transfer->valid_length / 2; i++) {
			int16_t value = buffer[i];
			sum += value * value;
		}
		break;
	case 4:
		for (i = 0; i < transfer->valid_length; i++) {
			// Lower 4 bits are I, upper 4 bits are Q
			int8_t value_i = (int8_t) (transfer->buffer[i] << 4) >> 4;
			int8_t value_q = (int8_t) transfer->buffer[i] >> 4;
			sum += (value_i * value_i) + (value_q * value_q);
		}
		break;
	default:
		for (i = 0; i < transfer->valid_length; i++) {
			int8_t value = transfer->buffer[i];
			sum += value * value;
		}
		break;
	}
	stream_power += sum;*/

	/* Now set the valid length to the bytes we put in the buffer. */
	transfer->valid_length = bytes_read;

	/* If the sample limit has been reached, this is the last data. */
	if (limit_num_samples && (bytes_to_xfer == 0)) {
		tx_complete = true;
		return 0;
	}

	/* If we filled the number of bytes needed, return normally. */
	if (bytes_read == bytes_to_read) {
		return 0;
	}

	/* Otherwise, the file ran short. If not repeating, this is the last data. */
	if ((!repeat) || (ftell(file) < 1)) {
		tx_complete = true;
		return 0;
	}

	/* If we get to here, we need to repeat the file until we fill the buffer. */
	while (bytes_read < bytes_to_read) {
		size_t extra_bytes_read;

		/* Rewind and read more samples. */
		rewind(file);
		extra_bytes_read =
			fread(transfer->buffer + bytes_read,
			      1,
			      bytes_to_read - bytes_read,
			      file);

		/* If no more bytes, error or file empty, use what we have. */
		if (extra_bytes_read == 0) {
			/* Report any error. */
			if (ferror(file)) {
				fprintf(stderr, "Could not read input file.\n");
				tx_complete = true;
				return 0;
			}
			if (ftell(file) < 1) {
				tx_complete = true;
				return 0;
			}
		}

		bytes_read += extra_bytes_read;
		transfer->valid_length += extra_bytes_read;
	}


	/* Then return normally. */
	return 0;
}

static void tx_complete_callback(hackrf_transfer* transfer, int success)
{
	// If a transfer failed to complete, stop the main loop.
	if (!success) {
		stop_main_loop();
		return;
	}

	/* Accumulate power (magnitude squared). */
	int32_t i;
	int16_t* buffer = NULL;
	uint64_t sum = 0;
	switch (transfer->buffer_shape) {
	case 16:
		buffer = (int16_t*) transfer->buffer;
		for (i = 0; i < transfer->valid_length / 2; i++) {
			int16_t value = buffer[i];
			sum += value * value;
		}
		break;
	case 4:
		for (i = 0; i < transfer->valid_length; i++) {
			// Lower 4 bits are I, upper 4 bits are Q
			int8_t value_i = (int8_t) (transfer->buffer[i] << 4) >> 4;
			int8_t value_q = (int8_t) transfer->buffer[i] >> 4;
			sum += (value_i * value_i) + (value_q * value_q);
		}
		break;
	default:
		for (i = 0; i < transfer->valid_length; i++) {
			int8_t value = transfer->buffer[i];
			sum += value * value;
		}
		break;
	}

	/* Update both running totals at approximately the same time. */
	byte_count += transfer->valid_length;
	stream_power += sum;

	//fprintf(stderr, "byte_count:  %u  valid_length: %u  stream_power: %llu  sum: %llu  \n", byte_count, transfer->valid_length, stream_power, sum);
}

static void flush_callback(void* flush_ctx, int success)
{
	if (success) {
		flush_complete = true;
	}
	stop_main_loop();
}

static int update_stats(hackrf_device* device, hackrf_m0_state* state, stats_t* stats)
{
	int result = hackrf_get_m0_state(device, state);

	if (result == HACKRF_SUCCESS) {
		/*
		 * Update 64-bit running totals, to handle wrapping of the 32-bit fields
		 * for M0 and M4 byte counts.
		 *
		 * The logic for handling wrapping works as follows:
		 *
		 * If a 32-bit count read from the HackRF is less than the lower 32 bits of
		 * the previous 64-bit running total, this indicates the 32-bit counter has
		 * wrapped since it was last read. Add 2^32 to the 64-bit total to account
		 * for this.
		 *
		 * Then, having accounted for the possible wrap, mask off the bottom 32
		 * bits of the 64-bit total, and replace them with the new 32-bit count.
		 *
		 * This should result in correct results as long as the 32-bit counter
		 * cannot wrap more than once between reads.
		 *
		 * We read the M0 state every second, and the counters will wrap every 107
		 * seconds at 20Msps, so this should be a safe assumption.
		 */
		if (state->m0_count < (stats->m0_total & 0xFFFFFFFF))
			stats->m0_total += 0x100000000;
		if (state->m4_count < (stats->m4_total & 0xFFFFFFFF))
			stats->m4_total += 0x100000000;
		stats->m0_total =
			(stats->m0_total & 0xFFFFFFFF00000000) | state->m0_count;
		stats->m4_total =
			(stats->m4_total & 0xFFFFFFFF00000000) | state->m4_count;
	}

	return result;
}

static void usage(const radio_limits_t* limits)
{
	printf("Usage:\n");
	printf("\t-h # this help\n");
	printf("\t[-d serial_number] # Serial number of desired HackRF.\n");
	printf("\t-r <filename> # Receive data into file (use '-' for stdout).\n");
	printf("\t-t <filename> # Transmit data from file (use '-' for stdin).\n");
	printf("\t-w # Receive data into file with WAV header and automatic name.\n");
	printf("\t   # This is for SDR# compatibility and may not work elsewhere.\n");
	printf("\t[-f freq_hz] # Frequency in Hz\n");
	if (limits) {
		printf("\t [%.2fMHz to %sMHz supported, %sMHz to %sMHz forceable]\n",
		       ((double) limits->frequency_rf.min / FREQ_ONE_MHZ),
		       u64toa((limits->frequency_rf.max / FREQ_ONE_MHZ),
			      &ascii_u64_data[0]),
		       u64toa((limits->frequency_rf_abs.min / FREQ_ONE_MHZ),
			      &ascii_u64_data[1]),
		       u64toa((limits->frequency_rf_abs.max / FREQ_ONE_MHZ),
			      &ascii_u64_data[2]));
	}
	printf("\t[-i if_freq_hz] # Intermediate Frequency (IF) in Hz\n");
	if (limits) {
		printf("\t [%sMHz to %sMHz supported, %sMHz to %sMHz forceable]\n",
		       u64toa((limits->frequency_if.min / FREQ_ONE_MHZ),
			      &ascii_u64_data[0]),
		       u64toa((limits->frequency_if.max / FREQ_ONE_MHZ),
			      &ascii_u64_data[1]),
		       u64toa((limits->frequency_if_abs.min / FREQ_ONE_MHZ),
			      &ascii_u64_data[2]),
		       u64toa((limits->frequency_if_abs.max / FREQ_ONE_MHZ),
			      &ascii_u64_data[3]));
	}
	printf("\t[-o lo_freq_hz] # Front-end Local Oscillator (LO) frequency in Hz\n");
	if (limits) {
		printf("\t [%.2fMHz to %sMHz supported]\n",
		       ((double) limits->frequency_lo.min / FREQ_ONE_MHZ),
		       u64toa((limits->frequency_lo.max / FREQ_ONE_MHZ),
			      &ascii_u64_data[0]));
	}
	printf("\t[-m image_reject] # Image rejection filter selection\n");
	printf("\t [0=bypass, 1=low pass, 2=high pass].\n");
	printf("\t[-a amp_enable] # RX/TX RF amplifier [1=Enable, 0=Disable].\n");
	printf("\t[-p antenna_enable] # Antenna port power, [1=Enable, 0=Disable].\n");

	printf("\t[-l gain_db] # RX LNA (IF) gain");
	if (limits) {
		printf(" [%" PRIu64 "-%" PRIu64 "dB, %udB steps]",
		       limits->gain_if_rx.min,
		       limits->gain_if_rx.max,
		       limits->gain_if_rx.step);
	}
	printf("\n");
	printf("\t[-g gain_db] # RX VGA (baseband) gain");
	if (limits) {
		printf(" [%" PRIu64 "-%" PRIu64 "dB, %udB steps]",
		       limits->gain_rf_rx.min,
		       limits->gain_rf_rx.max,
		       limits->gain_rf_rx.step);
	}
	printf("\n");
	printf("\t[-x gain_db] # TX VGA (IF) gain");
	if (limits) {
		printf(" [%" PRIu64 "-%" PRIu64 "dB, %udB steps]",
		       limits->gain_if_tx.min,
		       limits->gain_if_tx.max,
		       limits->gain_if_tx.step);
	}
	printf("\n");
	printf("\t[-s sample_rate_hz] # Sample rate in Hz\n");
	if (limits) {
		printf("\t [%s-%sMHz supported, default %sMHz]\n",
		       u64toa((limits->sample_rate.min / FREQ_ONE_MHZ),
			      &ascii_u64_data[0]),
		       u64toa((limits->sample_rate.max / FREQ_ONE_MHZ),
			      &ascii_u64_data[1]),
		       u64toa((DEFAULT_SAMPLE_RATE_HZ / FREQ_ONE_MHZ),
			      &ascii_u64_data[2]));
	}
	printf("\t[-N resample_rate] # Resampling rate. (HackRF Pro only)\n");
	if (limits) {
		printf("\t [%" PRIu64 "-%" PRIu64 " supported, default none]",
		       limits->resample_rate.min,
		       limits->resample_rate.max);
	}
	printf("\t[-F force] # Force use of parameters outside supported ranges.\n");
	printf("\t[-n num_samples] # Number of samples to transfer (default is unlimited).\n");
#ifndef _WIN32
	/* The required atomic load/store functions aren't available when using C with MSVC */
	printf("\t[-S buf_size] # Enable receive streaming with buffer size buf_size.\n");
#endif
	printf("\t[-B] # Print buffer statistics during transfer\n");
	printf("\t[-c amplitude] # CW signal source mode\n");
	if (limits) {
		printf("\t [amplitude 0-%u (DC value to DAC)].\n",
		       limits->cw_max_amplitude);
	}
	printf("\t[-R] # Repeat TX mode (default is off) \n");
	printf("\t[-b baseband_filter_bw_hz] # Set baseband filter bandwidth in Hz.\n");
	if (limits) {
		if (limits->board_id == BOARD_ID_PRALINE) {
			printf("\t [RX: %.2fMHz to %.2fMHz supported, default <= 0.75 * sample_rate_hz].\n", // TODO check 0.75
			       (double) limits->bb_bandwidth_rx.min / FREQ_ONE_MHZ,
			       (double) limits->bb_bandwidth_rx.max / FREQ_ONE_MHZ);
			printf("\t [TX: %.2fMHz to %.2fMHz supported, default <= 0.75 * sample_rate_hz].\n", // TODO check 0.75
			       (double) limits->bb_bandwidth_tx.min / FREQ_ONE_MHZ,
			       (double) limits->bb_bandwidth_tx.max / FREQ_ONE_MHZ);
		} else {
			printf("\t [Possible values: 1.75/2.5/3.5/5/5.5/6/7/8/9/10/12/14/15/20/24/28MHz, default <= 0.75 * sample_rate_hz].\n");
		}
	}
	printf("\t[-C ppm] # Set Internal crystal clock error in ppm.\n");
	printf("\t[-H] # Synchronize RX/TX to external trigger input.\n");
	printf("\t[-M mode] # Select radio configuration mode. (HackRF Pro only)\n");
	printf("\t [0=standard, 1=ext_precision_rx, 2=ext_precision_tx, 3=half_precision]\n");
}

static hackrf_device* device = NULL;

#ifdef _WIN32
BOOL WINAPI sighandler(int signum)
{
	if (CTRL_C_EVENT == signum || CTRL_BREAK_EVENT == signum) {
		interrupted = true;
		fprintf(stderr, "Caught signal %d\n", signum);
		stop_main_loop();
		return TRUE;
	}
	return FALSE;
}
#else
void sigint_callback_handler(int signum)
{
	interrupted = true;
	fprintf(stderr, "Caught signal %d\n", signum);
	do_exit = true;
}
#endif

#ifndef _WIN32
void sigalrm_callback_handler(int signum)
{
}
#endif

#define PATH_FILE_MAX_LEN (FILENAME_MAX)
#define DATE_TIME_MAX_LEN (32)

int main(int argc, char** argv)
{
	int opt;
	uint8_t board_id = BOARD_ID_UNDETECTED;
	char path_file[PATH_FILE_MAX_LEN];
	char date_time[DATE_TIME_MAX_LEN];
	const char* path = NULL;
	const char* serial_number = NULL;
	int result;
	time_t rawtime;
	struct tm* timeinfo;
	long int file_pos;
	int exit_code = EXIT_SUCCESS;
	struct timeval t_end;
	float time_diff;
	unsigned int lna_gain = 0, vga_gain = 0, txvga_gain = 0;
	hackrf_m0_state state;
	stats_t stats = {0, 0};

	while ((opt = getopt(
			argc,
			argv,
			"Hwr:t:f:i:o:m:a:p:s:Fn:b:l:g:x:c:d:C:M:N:RS:Bh?")) != EOF) {
		result = HACKRF_SUCCESS;
		switch (opt) {
		case 'H':
			hw_sync = true;
			break;
		case 'w':
			receive_wav = true;
			requested_mode_count++;
			break;

		case 'r':
			receive = true;
			requested_mode_count++;
			path = optarg;
			break;

		case 't':
			transmit = true;
			requested_mode_count++;
			path = optarg;
			break;

		case 'd':
			serial_number = optarg;
			break;

		case 'S':
			result = parse_u64(optarg, &stream_size);
			stream_buf = calloc(1, stream_size);
			break;

		case 'f':
			result = parse_frequency_fp(optarg, &freq_fp_hz);
			automatic_tuning = true;
			break;

		case 'i':
			result = parse_frequency_fp(optarg, &if_freq_fp_hz);
			if_freq = true;
			break;

		case 'o':
			result = parse_frequency_fp(optarg, &lo_freq_fp_hz);
			lo_freq = true;
			break;

		case 'm':
			image_reject = true;
			result = parse_u32(optarg, &image_reject_selection);
			break;

		case 'a':
			amp = true;
			result = parse_u32(optarg, &amp_enable);
			break;

		case 'p':
			antenna = true;
			result = parse_u32(optarg, &antenna_enable);
			break;

		case 'l':
			result = parse_u32(optarg, &lna_gain);
			break;

		case 'g':
			result = parse_u32(optarg, &vga_gain);
			break;

		case 'x':
			result = parse_u32(optarg, &txvga_gain);
			break;

		case 's':
			result = parse_sample_rate_fp(optarg, &sample_rate_fp_hz);
			sample_rate = true;
			break;

		case 'F':
			force_ranges = true;
			break;

		case 'n':
			limit_num_samples = true;
			result = parse_u64(optarg, &samples_to_xfer);
			//bytes_to_xfer = samples_to_xfer * 2ull;
			break;

		case 'B':
			display_stats = true;
			break;

		case 'b':
			result = parse_frequency_u32(optarg, &baseband_filter_bw_hz);
			baseband_filter_bw = true;
			break;

		case 'c':
			signalsource = true;
			requested_mode_count++;
			result = parse_u32(optarg, &amplitude);
			break;

		case 'R':
			repeat = true;
			break;

		case 'C':
			crystal_correct = true;
			result = parse_double(optarg, &crystal_correct_ppm);
			break;

		case 'M':
			result = parse_u32(optarg, &config_mode);
			break;

		case 'N':
			result = parse_u32(optarg, &resample_rate);
			break;

		case 'h':
		case '?':
			usage(NULL);
			return EXIT_SUCCESS;

		default:
			fprintf(stderr, "unknown argument '-%c %s'\n", opt, optarg);
			usage(NULL);
			return EXIT_FAILURE;
		}

		if (result != HACKRF_SUCCESS) {
			fprintf(stderr,
				"argument error: '-%c %s' %s (%d)\n",
				opt,
				optarg,
				hackrf_error_name(result),
				result);
			usage(NULL);
			return EXIT_FAILURE;
		}
	}

	result = hackrf_init();
	if (result != HACKRF_SUCCESS) {
		fprintf(stderr,
			"hackrf_init() failed: %s (%d)\n",
			hackrf_error_name(result),
			result);
		usage(NULL);
		return EXIT_FAILURE;
	}

	result = hackrf_open_mode_by_serial(config_mode, serial_number, &device);
	if (result != HACKRF_SUCCESS) {
		fprintf(stderr,
			"hackrf_open_mode_by_serial() failed: %s (%d)\n",
			hackrf_error_name(result),
			result);
		usage(NULL);
		return EXIT_FAILURE;
	}

	// Check if the requested configuration mode is supported by the current hardware.
	result = hackrf_board_id_read(device, &board_id);
	if (result != HACKRF_SUCCESS) {
		fprintf(stderr,
			"hackrf_board_id_read() failed: %s (%d)\n",
			hackrf_error_name(result),
			result);
		return EXIT_FAILURE;
	}
	if (board_id != BOARD_ID_PRALINE && config_mode != RADIO_CONFIG_STANDARD) {
		fprintf(stderr,
			"The selected configuration mode is not supported by this device.\n");
		return EXIT_FAILURE;
	}

	// Initialize board-specific variables.
	bytes_to_xfer = samples_to_xfer * bytes_per_sample(config_mode);

	// Get supported parameter values for the current hardware and requested configuration mode.
	radio_limits_t limits;
	result = radio_limits(board_id, config_mode, &limits);
	if (result != HACKRF_SUCCESS) {
		fprintf(stderr,
			"radio_limits() failed: %s (%d)\n",
			hackrf_error_name(result),
			result);
		return EXIT_FAILURE;
	}

	// Set defaults and check parameter values.
	if (!lna_gain) {
		lna_gain = limits.gain_if_rx.init;
	} else if (lna_gain % limits.gain_if_rx.step) {
		fprintf(stderr,
			"warning: lna_gain (-l) must be a multiple of %u\n",
			limits.gain_if_rx.step);
	}

	if (!vga_gain) {
		vga_gain = limits.gain_rf_rx.init;
	} else if (vga_gain % limits.gain_rf_rx.step) {
		fprintf(stderr,
			"warning: vga_gain (-g) must be a multiple of %u\n",
			limits.gain_rf_rx.step);
	}

	if (samples_to_xfer >= SAMPLES_TO_XFER_MAX) {
		fprintf(stderr,
			"argument error: num_samples must be less than %s/%sMio\n",
			u64toa(SAMPLES_TO_XFER_MAX, &ascii_u64_data[0]),
			u64toa((SAMPLES_TO_XFER_MAX / FREQ_ONE_MHZ), &ascii_u64_data[1]));
		usage(&limits);
		return EXIT_FAILURE;
	}

	if (if_freq || lo_freq || image_reject) {
		/* explicit tuning selected */
		if (!if_freq) {
			fprintf(stderr,
				"argument error: if_freq_hz must be specified for explicit tuning.\n");
			usage(&limits);
			return EXIT_FAILURE;
		}
		if (!image_reject) {
			fprintf(stderr,
				"argument error: image_reject must be specified for explicit tuning.\n");
			usage(&limits);
			return EXIT_FAILURE;
		}
		if (!lo_freq && (image_reject_selection != RF_PATH_FILTER_BYPASS)) {
			fprintf(stderr,
				"argument error: lo_freq_hz must be specified for explicit tuning unless image_reject is set to bypass.\n");
			usage(&limits);
			return EXIT_FAILURE;
		}
		if (((FP_FREQ(if_freq_fp_hz) > limits.frequency_if.max) ||
		     (FP_FREQ(if_freq_fp_hz) < limits.frequency_if.min)) &&
		    !force_ranges) {
			fprintf(stderr,
				"argument error: if_freq_hz should be between %s and %s.\n",
				u64toa(limits.frequency_if.min, &ascii_u64_data[0]),
				u64toa(limits.frequency_if.max, &ascii_u64_data[1]));
			usage(&limits);
			return EXIT_FAILURE;
		}
		if ((FP_FREQ(if_freq_fp_hz) > limits.frequency_if_abs.max) ||
		    (FP_FREQ(if_freq_fp_hz) < limits.frequency_if_abs.min)) {
			fprintf(stderr,
				"argument error: if_freq_hz must be between %s and %s.\n",
				u64toa(limits.frequency_if_abs.min, &ascii_u64_data[0]),
				u64toa(limits.frequency_if_abs.max, &ascii_u64_data[1]));
			usage(&limits);
			return EXIT_FAILURE;
		}
		if ((FP_FREQ(lo_freq_fp_hz) > limits.frequency_lo.max) ||
		    (FP_FREQ(lo_freq_fp_hz) < limits.frequency_lo.min)) {
			fprintf(stderr,
				"argument error: lo_freq_hz shall be between %s and %s.\n",
				u64toa(limits.frequency_lo.min, &ascii_u64_data[0]),
				u64toa(limits.frequency_lo.max, &ascii_u64_data[1]));
			usage(&limits);
			return EXIT_FAILURE;
		}
		if (image_reject_selection > 2) {
			fprintf(stderr,
				"argument error: image_reject must be 0, 1, or 2 .\n");
			usage(&limits);
			return EXIT_FAILURE;
		}
		if (automatic_tuning) {
			fprintf(stderr,
				"warning: freq_hz ignored by explicit tuning selection.\n");
			automatic_tuning = false;
		}
		switch (image_reject_selection) {
		case RF_PATH_FILTER_BYPASS:
			freq_fp_hz = if_freq_fp_hz;
			break;
		case RF_PATH_FILTER_LOW_PASS:
			freq_fp_hz = (if_freq_fp_hz > lo_freq_fp_hz) ?
				if_freq_fp_hz - lo_freq_fp_hz :
				lo_freq_fp_hz - if_freq_fp_hz;
			break;
		case RF_PATH_FILTER_HIGH_PASS:
			freq_fp_hz = if_freq_fp_hz + lo_freq_fp_hz;
			break;
		default:
			freq_fp_hz = FREQ_FP(DEFAULT_FREQ_HZ);
			break;
		}
		fprintf(stderr,
			"explicit tuning specified for %s Hz.\n",
			frequency_fp64toa(freq_fp_hz, &ascii_fp64_data[0]));

	} else if (automatic_tuning) {
		if (((FP_FREQ(freq_fp_hz) > limits.frequency_rf.max) ||
		     (FP_FREQ(freq_fp_hz) < limits.frequency_rf.min)) &&
		    !force_ranges) {
			fprintf(stderr,
				"argument error: freq_hz should be between %s and %s.\n",
				u64toa(limits.frequency_rf.min, &ascii_u64_data[0]),
				u64toa(limits.frequency_rf.max, &ascii_u64_data[1]));
			usage(&limits);
			return EXIT_FAILURE;
		}
		if (FP_FREQ(freq_fp_hz) > limits.frequency_rf_abs.max) {
			fprintf(stderr,
				"argument error: freq_hz must be between %s and %s.\n",
				u64toa(limits.frequency_rf_abs.min, &ascii_u64_data[0]),
				u64toa(limits.frequency_rf_abs.max, &ascii_u64_data[1]));
			usage(&limits);
			return EXIT_FAILURE;
		}
	} else {
		/* Use default freq */
		freq_fp_hz = FREQ_FP(DEFAULT_FREQ_HZ);
		automatic_tuning = true;
	}

	if (amp) {
		if (amp_enable > 1) {
			fprintf(stderr, "argument error: amp_enable shall be 0 or 1.\n");
			usage(&limits);
			return EXIT_FAILURE;
		}
	}

	if (antenna) {
		if (antenna_enable > 1) {
			fprintf(stderr,
				"argument error: antenna_enable shall be 0 or 1.\n");
			usage(&limits);
			return EXIT_FAILURE;
		}
	}

	if (sample_rate) {
		fprintf(stderr,
			"Setting sample rate to: %s Sa/s\n",
			sample_rate_fp64toa(sample_rate_fp_hz, &ascii_fp64_data[0]));
		if (FP_SR(sample_rate_fp_hz) > limits.sample_rate.max && !force_ranges) {
			fprintf(stderr,
				"argument error: sample_rate_hz should be less than or equal to %" PRIu64
				" Sa/s, %.03f MSa/s\n",
				limits.sample_rate.max,
				(float) (limits.sample_rate.max / FREQ_ONE_MHZ));
			usage(&limits);
			return EXIT_FAILURE;
		}
		if (FP_SR(sample_rate_fp_hz) < limits.sample_rate.min && !force_ranges) {
			fprintf(stderr,
				"argument error: sample_rate_hz should be greater than or equal to %" PRIu64
				" Sa/s / %.03f MSa/s\n",
				limits.sample_rate.min,
				(float) (limits.sample_rate.min / FREQ_ONE_MHZ));
			usage(&limits);
			return EXIT_FAILURE;
		}
	} else {
		sample_rate_fp_hz = SR_FP(DEFAULT_SAMPLE_RATE_HZ);
	}

	if (resample_rate) {
		fprintf(stderr, "RESAMPLE_RATE: %u, MIN: %llu, MAX: %llu\n", resample_rate, limits.resample_rate.min, limits.resample_rate.max);
		fprintf(stderr,
			"Setting resample rate to: %dx (2^%f) TODO\n",
			resample_rate,
			log2(resample_rate));
		if ((resample_rate & (resample_rate - 1)) != 0 && !force_ranges) {
			fprintf(stderr,
				"argument error: resample rate should be a power of two\n");
			usage(&limits);
			return EXIT_FAILURE;
		}
		if (resample_rate > limits.resample_rate.max && !force_ranges) {
			fprintf(stderr,
				"argument error: resample rate should be less than or equal to %" PRIu64
				"\n",
				limits.resample_rate.max);
			usage(&limits);
			return EXIT_FAILURE;
		}
		if (resample_rate < limits.resample_rate.min && !force_ranges) {
			fprintf(stderr,
				"argument error: resample rate should be greater than or equal to %" PRIu64
				"\n",
				limits.resample_rate.min);
			usage(&limits);
			return EXIT_FAILURE;
		}
	}

	if (baseband_filter_bw) {
		uint64_t baseband_filter_bw_min =
			receive ? limits.bb_bandwidth_rx.min : limits.bb_bandwidth_tx.min;
		uint64_t baseband_filter_bw_max =
			receive ? limits.bb_bandwidth_rx.max : limits.bb_bandwidth_tx.max;

		if (baseband_filter_bw_hz > baseband_filter_bw_max) {
			fprintf(stderr,
				"argument error: baseband_filter_bw_hz must be less or equal to %" PRIu64
				" Hz/%.03f MHz\n",
				baseband_filter_bw_max,
				(float) (baseband_filter_bw_max / FREQ_ONE_MHZ));
			usage(&limits);
			return EXIT_FAILURE;
		}

		if (baseband_filter_bw_hz < baseband_filter_bw_min) {
			fprintf(stderr,
				"argument error: baseband_filter_bw_hz must be greater or equal to %" PRIu64
				" Hz/%.03f MHz\n",
				baseband_filter_bw_min,
				(float) (baseband_filter_bw_min / FREQ_ONE_MHZ));
			usage(&limits);
			return EXIT_FAILURE;
		}

		/* Compute nearest freq for bw filter */
		baseband_filter_bw_hz =
			hackrf_compute_baseband_filter_bw(baseband_filter_bw_hz);
	}

	if (requested_mode_count > 1) {
		fprintf(stderr, "specify only one of: -t, -c, -r, -w\n");
		usage(&limits);
		return EXIT_FAILURE;
	}

	if (requested_mode_count < 1) {
		fprintf(stderr, "specify one of: -t, -c, -r, -w\n");
		usage(&limits);
		return EXIT_FAILURE;
	}

	if (receive) {
		transceiver_mode = TRANSCEIVER_MODE_RX;
	}

	if (transmit) {
		transceiver_mode = TRANSCEIVER_MODE_TX;
	}

	if (signalsource) {
		transceiver_mode = TRANSCEIVER_MODE_SS;
		if (amplitude > limits.cw_max_amplitude &&
		    !force_ranges) { // TODO drop forceable when finished testing
			fprintf(stderr,
				"argument error: amplitude must be between 0 and %u.\n",
				limits.cw_max_amplitude);
			usage(&limits);
			return EXIT_FAILURE;
		}
	}

	// Check if the transceiver mode is supported by the requested configuration mode.
	switch (config_mode) {
	case RADIO_CONFIG_EXT_PRECISION_RX:
		if ((transceiver_mode == TRANSCEIVER_MODE_TX) ||
		    (transceiver_mode == TRANSCEIVER_MODE_SS)) {
			fprintf(stderr,
				"The selected configuration mode does not support transmit operations.\n");
			return EXIT_FAILURE;
		}
		break;
	case RADIO_CONFIG_EXT_PRECISION_TX:
		if (transceiver_mode == TRANSCEIVER_MODE_RX) {
			fprintf(stderr,
				"The selected configuration mode does not support receive operations.\n");
			return EXIT_FAILURE;
		}
		break;
	default:
		break;
	}

	if (receive_wav) {
		time(&rawtime);
		timeinfo = localtime(&rawtime);
		transceiver_mode = TRANSCEIVER_MODE_RX;
		/* File format HackRF Year(2013), Month(11), Day(28), Hour Min Sec+Z, Freq kHz, IQ.wav */
		strftime(date_time, DATE_TIME_MAX_LEN, "%Y%m%d_%H%M%S", timeinfo);
		snprintf(
			path_file,
			PATH_FILE_MAX_LEN,
			"HackRF_%sZ_%ukHz_IQ.wav",
			date_time,
			(uint32_t) (FP_FREQ(freq_fp_hz) / (1000ull)));
		path = path_file;
		fprintf(stderr, "Receive wav file: %s\n", path);
	}

	// In signal source mode, the PATH argument is neglected.
	if (transceiver_mode != TRANSCEIVER_MODE_SS) {
		if (path == NULL) {
			fprintf(stderr, "specify a path to a file to transmit/receive\n");
			usage(&limits);
			return EXIT_FAILURE;
		}
	}

	// Change the freq and sample rate to correct the crystal clock error.
	if (crystal_correct) {
		sample_rate_fp_hz = (fp_28_36_t) muldiv_fp64(
			sample_rate_fp_hz,
			(fp_28_36_t) double_to_fp(1000000.0 - crystal_correct_ppm, 36),
			(fp_28_36_t) SR_FP(1000000));
		freq_fp_hz = (fp_40_24_t) muldiv_fp64(
			freq_fp_hz,
			(fp_40_24_t) double_to_fp(1000000.0 - crystal_correct_ppm, 24),
			(fp_40_24_t) FREQ_FP(1000000));
	}

	if (transceiver_mode != TRANSCEIVER_MODE_SS) {
		if (transceiver_mode == TRANSCEIVER_MODE_RX) {
			if (strcmp(path, "-") == 0) {
				file = stdout;
			} else {
				file = fopen(path, "wb");
			}
		} else {
			if (strcmp(path, "-") == 0) {
				file = stdin;
			} else {
				file = fopen(path, "rb");
			}
		}

		if (file == NULL) {
			fprintf(stderr, "Failed to open file: %s\n", path);
			return EXIT_FAILURE;
		}
		/* Change file buffer to have bigger one to store or read data on/to HDD */
		result = setvbuf(file, NULL, _IOFBF, FD_BUFFER_SIZE);
		if (result != 0) {
			fprintf(stderr, "setvbuf() failed: %d\n", result);
			usage(&limits);
			return EXIT_FAILURE;
		}
	}

	/* Write Wav header */
	if (receive_wav) {
		fwrite(&wave_file_hdr, 1, sizeof(t_wav_file_hdr), file);
	}

#ifdef _WIN32
	SetConsoleCtrlHandler((PHANDLER_ROUTINE) sighandler, TRUE);
#else
	signal(SIGINT, &sigint_callback_handler);
	signal(SIGILL, &sigint_callback_handler);
	signal(SIGFPE, &sigint_callback_handler);
	signal(SIGSEGV, &sigint_callback_handler);
	signal(SIGTERM, &sigint_callback_handler);
	signal(SIGABRT, &sigint_callback_handler);
#endif

#ifdef _WIN32
	interrupt_handle = CreateEvent(NULL, TRUE, FALSE, NULL);
#else
	signal(SIGALRM, &sigalrm_callback_handler);
#endif

	fprintf(stderr,
		"call hackrf_radio_set_sample_rate(%s Sa/s, %d)\n",
		sample_rate_fp64toa(sample_rate_fp_hz, &ascii_fp64_data[0]),
		resample_rate);
	result = hackrf_radio_set_sample_rate(device, sample_rate_fp_hz, resample_rate);
	if (result != HACKRF_SUCCESS) {
		fprintf(stderr,
			"hackrf_radio_set_sample_rate() failed: %s (%d)\n",
			hackrf_error_name(result),
			result);
		usage(&limits);
		return EXIT_FAILURE;
	}

	// Retrieve radio sample rate.
	fp_28_36_t radio_sample_rate = 0;
	uint64_t radio_resample_tx = 0;
	uint64_t radio_resample_rx = 0;
	uint64_t radio_resample_rate = 0;
	fp_28_36_t radio_afe_rate = 0;

	fp_28_36_t requested_sample_rate = 0;
	uint64_t requested_resample_rx = 0;
	uint64_t requested_resample_tx = 0;
	uint64_t requested_resample_rate = 0;
	fp_28_36_t requested_afe_rate = 0;

	// via registers
	result = hackrf_radio_read_register(device, 0, RADIO_SAMPLE_RATE, &radio_sample_rate);
	result = hackrf_radio_read_register(device, 0, RADIO_RESAMPLE_TX, &radio_resample_tx);
	result = hackrf_radio_read_register(device, 0, RADIO_RESAMPLE_RX, &radio_resample_rx);
	result = hackrf_radio_read_register(device, 0, RADIO_RESAMPLE_RATE, &radio_resample_rate);
	result = hackrf_radio_read_register(device, 0, RADIO_AFE_RATE, &radio_afe_rate);
	result = hackrf_radio_read_register(device, 1, RADIO_SAMPLE_RATE, &requested_sample_rate);
	result = hackrf_radio_read_register(device, 1, RADIO_RESAMPLE_TX, &requested_resample_tx);
	result = hackrf_radio_read_register(device, 1, RADIO_RESAMPLE_RX, &requested_resample_rx);
	result = hackrf_radio_read_register(device, 1, RADIO_RESAMPLE_RATE, &requested_resample_rate);
	result = hackrf_radio_read_register(device, 1, RADIO_AFE_RATE, &requested_afe_rate);

	fprintf(stderr, "\n");
	fprintf(stderr, "  radio_sample_rate: %" PRIi64 " \t requested: %" PRIi64 "\n",
	       FP_SR(radio_sample_rate),
	       FP_SR(requested_sample_rate));
	fprintf(stderr, "  radio_afe_rate:    %" PRIi64 " \t requested: %" PRIi64 "\n",
	       FP_SR(radio_afe_rate),
	       FP_SR(requested_afe_rate));
	fprintf(stderr, "  radio_resample_tx:  %" PRIi64 " \t requested: %" PRIi64 "\n",
	       radio_resample_tx,
	       requested_resample_tx);
	fprintf(stderr, "  radio_resample_rx:  %" PRIi64 " \t requested: %" PRIi64 "\n",
	       radio_resample_rx,
	       requested_resample_rx);
	fprintf(stderr, "  radio_resample_rate:  %" PRIi64 " \t requested: %" PRIi64 "\n",
	       radio_resample_rate,
	       requested_resample_rate);
	fprintf(stderr, "\n");

	// via api
	/*uint64_t*/ radio_resample_rate = 0;
	// TODO this will fail on older firmware versions, we don't want that!
	result = hackrf_radio_get_sample_rate(
		device,
		&radio_sample_rate,
		&radio_resample_rate);
	if (result != HACKRF_SUCCESS) {
		fprintf(stderr,
			"hackrf_radio_get_sample_rate() failed: %s (%d)\n",
			hackrf_error_name(result),
			result);
		return EXIT_FAILURE;
	}
	fprintf(stderr, "  sample_rate: %" PRIu64 " \t resample_rate: %" PRIu64 "\n",
	       FP_SR(radio_sample_rate),
	       radio_resample_rate);
	fprintf(stderr, "\n");

	if (baseband_filter_bw) {
		fprintf(stderr,
			"call hackrf_set_baseband_filter_bandwidth(%d Hz/%.03f MHz)\n",
			baseband_filter_bw_hz,
			((float) baseband_filter_bw_hz / (float) FREQ_ONE_MHZ));
		result = hackrf_set_baseband_filter_bandwidth(
			device,
			baseband_filter_bw_hz);
		if (result != HACKRF_SUCCESS) {
			fprintf(stderr,
				"hackrf_set_baseband_filter_bandwidth() failed: %s (%d)\n",
				hackrf_error_name(result),
				result);
			usage(&limits);
			return EXIT_FAILURE;
		}
	}

	fprintf(stderr, "call hackrf_set_hw_sync_mode(%d)\n", hw_sync ? 1 : 0);
	result = hackrf_set_hw_sync_mode(
		device,
		hw_sync ? HW_SYNC_MODE_ON : HW_SYNC_MODE_OFF);
	if (result != HACKRF_SUCCESS) {
		fprintf(stderr,
			"hackrf_set_hw_sync_mode() failed: %s (%d)\n",
			hackrf_error_name(result),
			result);
		return EXIT_FAILURE;
	}

	if (result != HACKRF_SUCCESS) {
		fprintf(stderr,
			"hackrf_start_?x() failed: %s (%d)\n",
			hackrf_error_name(result),
			result);
		usage(&limits);
		return EXIT_FAILURE;
	}

	if (automatic_tuning) {
		fprintf(stderr,
			"call hackrf_radio_set_frequency(%s Hz/%.03f MHz)\n",
			frequency_fp64toa(freq_fp_hz, &ascii_fp64_data[0]),
			((float) FP_FREQ(freq_fp_hz) / (float) FREQ_ONE_MHZ));
		result = hackrf_radio_set_frequency(device, freq_fp_hz);
		if (result != HACKRF_SUCCESS) {
			fprintf(stderr,
				"hackrf_radio_set_frequency() failed: %s (%d)\n",
				hackrf_error_name(result),
				result);
			usage(&limits);
			return EXIT_FAILURE;
		}
	} else {
		fprintf(stderr,
			"call hackrf_set_freq_explicit() with %s Hz IF, %s Hz LO, %s\n",
			frequency_fp64toa(if_freq_fp_hz, &ascii_fp64_data[0]),
			frequency_fp64toa(lo_freq_fp_hz, &ascii_fp64_data[0]),
			hackrf_filter_path_name(image_reject_selection));
		result = hackrf_radio_set_frequency_explicit(
			device,
			if_freq_fp_hz,
			lo_freq_fp_hz,
			image_reject_selection);
		if (result != HACKRF_SUCCESS) {
			fprintf(stderr,
				"hackrf_set_freq_explicit() failed: %s (%d)\n",
				hackrf_error_name(result),
				result);
			usage(&limits);
			return EXIT_FAILURE;
		}
	}

	if (amp) {
		fprintf(stderr, "call hackrf_set_amp_enable(%u)\n", amp_enable);
		result = hackrf_set_amp_enable(device, (uint8_t) amp_enable);
		if (result != HACKRF_SUCCESS) {
			fprintf(stderr,
				"hackrf_set_amp_enable() failed: %s (%d)\n",
				hackrf_error_name(result),
				result);
			usage(&limits);
			return EXIT_FAILURE;
		}
	}

	if (antenna) {
		fprintf(stderr, "call hackrf_set_antenna_enable(%u)\n", antenna_enable);
		result = hackrf_set_antenna_enable(device, (uint8_t) antenna_enable);
		if (result != HACKRF_SUCCESS) {
			fprintf(stderr,
				"hackrf_set_antenna_enable() failed: %s (%d)\n",
				hackrf_error_name(result),
				result);
			usage(&limits);
			return EXIT_FAILURE;
		}
	}

	if (transceiver_mode == TRANSCEIVER_MODE_RX) {
		result = hackrf_set_vga_gain(device, vga_gain);
		result |= hackrf_set_lna_gain(device, lna_gain);
		result |= hackrf_start_rx(device, rx_callback, NULL);
	} else {
		result = hackrf_set_txvga_gain(device, txvga_gain);
		result |= hackrf_enable_tx_flush(device, flush_callback, NULL);
		result |= hackrf_set_tx_block_complete_callback(
			device,
			tx_complete_callback);
		result |= hackrf_start_tx(device, tx_callback, NULL);
	}

	if (limit_num_samples) {
		fprintf(stderr,
			"Samples to transfer: %s / %sMio\n",
			u64toa(samples_to_xfer, &ascii_u64_data[0]),
			u64toa((samples_to_xfer / FREQ_ONE_MHZ), &ascii_u64_data[1]));
	}

	gettimeofday(&t_start, NULL);
	gettimeofday(&time_start, NULL); // TODO why do we have both t_start and time_start ?

	fprintf(stderr, "Stop with Ctrl-C\n");

	// Set up an interval timer which will fire once per second.
#ifdef _WIN32
	HANDLE timer_handle = CreateWaitableTimer(NULL, FALSE, NULL);
	LARGE_INTEGER due_time;
	due_time.QuadPart = -10000000LL;
	LONG period = 1000;
	SetWaitableTimer(timer_handle, &due_time, period, NULL, NULL, 0);
#else
	struct itimerval interval_timer = {
		.it_interval = {.tv_sec = 1, .tv_usec = 0},
		.it_value = {.tv_sec = 1, .tv_usec = 0}};
	setitimer(ITIMER_REAL, &interval_timer, NULL);
#endif
	uint64_t byte_count_total = 0;
	while (!do_exit) {
		struct timeval time_now;
		float time_difference, transfer_rate, sample_rate;
		if (stream_size > 0) {
#ifndef _WIN32
			if (stream_head == stream_tail) {
				usleep(10000); // queue empty
			} else {
				ssize_t len;
				ssize_t bytes_written;
				uint32_t _st =
					__atomic_load_n(&stream_tail, __ATOMIC_ACQUIRE);
				if (stream_head < _st)
					len = _st - stream_head;
				else
					len = stream_size - stream_head;
				bytes_written =
					fwrite(stream_buf + stream_head, 1, len, file);
				if (len != bytes_written) {
					fprintf(stderr, "write failed");
					do_exit = true;
				};
				stream_head = (stream_head + len) % stream_size;
			}
			if (stream_drop > 0) {
				uint32_t drops = __atomic_exchange_n(
					&stream_drop,
					0,
					__ATOMIC_SEQ_CST);
				fprintf(stderr, "dropped frames: [%d]\n", drops);
			}
#endif
		} else {
			uint64_t byte_count_now;
			uint64_t stream_power_now;
#ifdef _WIN32
			// Wait for interval timer event, or interrupt event.
			HANDLE handles[] = {timer_handle, interrupt_handle};
			WaitForMultipleObjects(2, handles, FALSE, INFINITE);
#else
			// Wait for SIGALRM from interval timer, or another signal.
			pause();
#endif
			gettimeofday(&time_now, NULL);

			/* Read and reset both totals at approximately the same time. */
			byte_count_total += byte_count;
			byte_count_now = byte_count;
			stream_power_now = stream_power;
			byte_count = 0;
			stream_power = 0;

			time_difference = TimevalDiff(&time_now, &time_start);
			transfer_rate = (float) byte_count_now / time_difference;

			uint64_t sample_count_now =
				byte_count_now / bytes_per_sample(config_mode);
			sample_rate = (float) sample_count_now / time_difference;

			if ((byte_count_now == 0) && (hw_sync)) {
				fprintf(stderr, "Waiting for trigger...\n");
			} else if (!((byte_count_now == 0) && (flush_complete))) {
				fprintf(stderr,
					"\ttime_difference:  %4.4f\n",
					time_difference);
				fprintf(stderr,
					"\tbyte_count_now:   %" PRIu64 "\n",
					byte_count_now);
				fprintf(stderr,
					"\tstream_power_now: %llu\n",
					stream_power_now);
				fprintf(stderr,
					"\tsample_count_now: %f MSa/s\n",
					sample_count_now / 1e6);
				//double full_scale_ratio = (double) stream_power_now / (byte_count_now * 127 * 127);
				//double dB_full_scale = 10 * log10(full_scale_ratio) + 3.0;

				double full_scale_ratio = calculate_full_scale_ratio(
					stream_power_now,
					sample_count_now,
					config_mode,
					radio_resample_rate);
				double dB_full_scale = 10 * log10(full_scale_ratio) + 3.0;

				fprintf(stderr,
					"%4.1f MB / %5.3f sec = %4.1f MB/s (%4.2f MSa/s), average power %3.1f dBfs",
					(byte_count_now / 1e6f),
					time_difference,
					(transfer_rate / 1e6f),
					(sample_rate / 1e6f),
					dB_full_scale);
				if (display_stats) {
					bool tx = transmit || signalsource;
					result = update_stats(device, &state, &stats);
					if (result != HACKRF_SUCCESS)
						fprintf(stderr,
							"\nhackrf_get_m0_state() failed: %s (%d)\n",
							hackrf_error_name(result),
							result);
					else
						fprintf(stderr,
							", %d bytes %s in buffer, %u %s, longest %u bytes\n",
							tx ? state.m4_count -
									state.m0_count :
							     state.m0_count -
									state.m4_count,
							tx ? "filled" : "free",
							state.num_shortfalls,
							tx ? "underruns" : "overruns",
							state.longest_shortfall);
				} else {
					fprintf(stderr, "\n");
				}
			}

			time_start = time_now;

			if ((byte_count_now == 0) && (!hw_sync) && (!flush_complete)) {
				exit_code = EXIT_FAILURE;
				fprintf(stderr,
					"\nCouldn't transfer any bytes for one second.\n");
				break;
			}
		}
	}

	gettimeofday(&t_end, NULL);
	time_diff = TimevalDiff(&t_end, &t_start);
	fprintf(stderr, "Total time:     %5.5f s\n", time_diff);

	uint64_t sample_count_total = byte_count_total / bytes_per_sample(config_mode);

	float transfer_rate_total = (float) byte_count_total / time_diff;
	float sample_rate_total = (float) sample_count_total / time_diff;

	fprintf(stderr,
		"Total bytes:    %" PRIu64 " @ %.2f MB/s\n",
		byte_count_total,
		transfer_rate_total / 1e6f);
	fprintf(stderr,
		"Total samples:  %" PRIu64 " @ %.2f MSa/s\n",
		sample_count_total,
		sample_rate_total / 1e6f);

	// Stop interval timer.
#ifdef _WIN32
	CancelWaitableTimer(timer_handle);
	CloseHandle(timer_handle);
#else
	interval_timer.it_value.tv_sec = 0;
	setitimer(ITIMER_REAL, &interval_timer, NULL);
#endif
	result = hackrf_is_streaming(device);
	if (do_exit) {
		fprintf(stderr, "\nExiting...\n");
	} else {
		fprintf(stderr,
			"\nExiting... hackrf_is_streaming() result: %s (%d)\n",
			hackrf_error_name(result),
			result);
	}

	if (device != NULL) {
		if (receive || receive_wav) {
			result = hackrf_stop_rx(device);
			if (result != HACKRF_SUCCESS) {
				fprintf(stderr,
					"hackrf_stop_rx() failed: %s (%d)\n",
					hackrf_error_name(result),
					result);
			} else {
				fprintf(stderr, "hackrf_stop_rx() done\n");
			}
		}

		if (transmit || signalsource) {
			result = hackrf_stop_tx(device);
			if (result != HACKRF_SUCCESS) {
				fprintf(stderr,
					"hackrf_stop_tx() failed: %s (%d)\n",
					hackrf_error_name(result),
					result);
			} else {
				fprintf(stderr, "hackrf_stop_tx() done\n");
			}
		}

		if (display_stats) {
			result = update_stats(device, &state, &stats);
			if (result != HACKRF_SUCCESS) {
				fprintf(stderr,
					"hackrf_get_m0_state() failed: %s (%d)\n",
					hackrf_error_name(result),
					result);
			} else {
				fprintf(stderr,
					"Transfer statistics:\n"
					"%" PRIu64 " bytes transferred by M0\n"
					"%" PRIu64 " bytes transferred by M4\n"
					"%u %s, longest %u bytes\n",
					stats.m0_total,
					stats.m4_total,
					state.num_shortfalls,
					(transmit || signalsource) ? "underruns" :
								     "overruns",
					state.longest_shortfall);
			}
		}

		result = hackrf_close(device);
		if (result != HACKRF_SUCCESS) {
			fprintf(stderr,
				"hackrf_close() failed: %s (%d)\n",
				hackrf_error_name(result),
				result);
		} else {
			fprintf(stderr, "hackrf_close() done\n");
		}

		hackrf_exit();
		fprintf(stderr, "hackrf_exit() done\n");
	}

	if (file != NULL) {
		if (receive_wav) {
			/* Get size of file */
			file_pos = ftell(file);
			/* Update Wav Header */
			wave_file_hdr.hdr.size = file_pos - 8;
			wave_file_hdr.fmt_chunk.dwSamplesPerSec =
				FP_SR(sample_rate_fp_hz);
			wave_file_hdr.fmt_chunk.dwAvgBytesPerSec =
				wave_file_hdr.fmt_chunk.dwSamplesPerSec * 2;
			wave_file_hdr.data_chunk.chunkSize =
				file_pos - sizeof(t_wav_file_hdr);
			/* Overwrite header with updated data */
			rewind(file);
			fwrite(&wave_file_hdr, 1, sizeof(t_wav_file_hdr), file);
		}
		if (file != stdin) {
			fflush(file);
		}
		if ((file != stdout) && (file != stdin)) {
			fclose(file);
			file = NULL;
			fprintf(stderr, "fclose() done\n");
		}
	}
	fprintf(stderr, "exit\n");
	return exit_code;
}
