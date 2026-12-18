/*
 * Copyright 2025-2026 Great Scott Gadgets <info@greatscottgadgets.com>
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

#include "radio.h"

#include <string.h>

#include <libopencm3/cm3/nvic.h>

#include "clock_gen.h"
#include "clock_io.h"
#include "fixed_point.h"
#include "max283x.h"
#include "mixer.h"
#include "platform_detect.h"
#include "rf_path.h"
#include "transceiver_mode.h"
#include "tuning.h"
#include "u128.h"
#ifdef IS_PRALINE
	#include "fpga.h"
	#include "tune_config.h"
#endif

#define MIN(x, y) ((x) < (y) ? (x) : (y))
#define MAX(x, y) ((x) > (y) ? (x) : (y))

/* Driver instance. */
radio_t radio;

void radio_init(radio_t* const radio)
{
	for (uint8_t bank = 0; bank < RADIO_NUM_BANKS; bank++) {
		for (uint8_t reg = 0; reg < RADIO_NUM_REGS; reg++) {
			radio->config[bank][reg] = RADIO_UNSET;
		}
	}
	radio->config_mode = RADIO_CONFIG_STANDARD;
	radio->config[RADIO_BANK_APPLIED][RADIO_OPMODE] = TRANSCEIVER_MODE_OFF;
	radio->config[RADIO_BANK_REQUESTED][RADIO_OPMODE] = TRANSCEIVER_MODE_OFF;
	radio->config[RADIO_BANK_IDLE][RADIO_OPMODE] = TRANSCEIVER_MODE_OFF;
	radio->config[RADIO_BANK_RX][RADIO_OPMODE] = TRANSCEIVER_MODE_RX;
	radio->config[RADIO_BANK_TX][RADIO_OPMODE] = TRANSCEIVER_MODE_TX;
	radio->config[RADIO_BANK_IDLE][RADIO_BIAS_TEE] = false;
	radio->regs_dirty = 0;
	radio->regs_locked = 0;
}

static inline void mark_dirty(radio_t* const radio, radio_register_t reg)
{
	radio->regs_dirty |= (1 << reg);
}

static inline bool check_locked(radio_t* const radio, radio_register_t reg)
{
	return radio->regs_locked & (1 << reg);
}

radio_error_t radio_reg_write(
	radio_t* const radio,
	const radio_register_bank_t bank,
	const radio_register_t reg,
	const uint64_t value)
{
	if (reg > RADIO_NUM_REGS) {
		return RADIO_ERR_INVALID_REGISTER;
	}

	if (check_locked(radio, reg)) {
		return RADIO_ERR_LOCKED_REGISTER;
	}

	switch (bank) {
	case RADIO_BANK_REQUESTED:
		mark_dirty(radio, reg);
		/* fall through */
	case RADIO_BANK_IDLE:
	case RADIO_BANK_RX:
	case RADIO_BANK_TX:
		radio->config[bank][reg] = value;
		break;
	case RADIO_BANK_ALL:
		for (uint8_t b = 1; b < RADIO_NUM_BANKS; b++) {
			radio->config[b][reg] = value;
		}
		mark_dirty(radio, reg);
		break;
	default:
		return RADIO_ERR_INVALID_BANK;
	}

	return RADIO_OK;
}

uint64_t radio_reg_read(
	radio_t* const radio,
	const radio_register_bank_t bank,
	const radio_register_t reg)
{
	return radio->config[bank][reg];
}

radio_error_t radio_reg_lock(
	radio_t* const radio,
	const radio_register_t reg,
	const bool locked)
{
	if (reg > RADIO_NUM_REGS) {
		return RADIO_ERR_INVALID_REGISTER;
	}

	radio->regs_locked = (radio->regs_locked & ~(1 << reg)) | (locked << reg);

	return RADIO_OK;
}

static uint32_t radio_update_direction(radio_t* const radio, uint64_t* bank)
{
	const uint64_t requested = bank[RADIO_OPMODE];

	if (requested == RADIO_UNSET) {
		return 0;
	}

	rf_path_direction_t direction;
	switch (bank[RADIO_OPMODE]) {
	case TRANSCEIVER_MODE_TX:
	case TRANSCEIVER_MODE_SS:
		direction = RF_PATH_DIRECTION_TX;
		break;
	case TRANSCEIVER_MODE_RX:
	case TRANSCEIVER_MODE_RX_SWEEP:
		direction = RF_PATH_DIRECTION_RX;
		break;
	default:
		direction = RF_PATH_DIRECTION_OFF;
	}
	radio->config[RADIO_BANK_APPLIED][RADIO_OPMODE] = requested;
	rf_path_set_direction(&rf_path, direction);
	return (1 << RADIO_OPMODE);
}

/* Apply correction to a true frequency to get an adjusted frequency. */
static uint64_t adjust(uint64_t freq, uint64_t correction)
{
	/* skip if we can */
	if (correction == FRAC_ONE) {
		return freq;
	}

	u128 product = u128_multiply(freq, correction);

	/* product >> 63 */
	return (product.hi << 1) | (product.lo >> 63);
}

/* Given an adjusted frequency and correction, return the true frequency. */
static uint64_t unadjust(uint64_t freq, uint64_t correction)
{
	/* skip if we can */
	if (correction == FRAC_ONE) {
		return freq;
	}

	/* (1 << (63 + 63)) */
	u128 numerator = (u128){
		.hi = 1ULL << 62,
		.lo = 0,
	};
	u128 denominator = (u128){
		.hi = 0,
		.lo = correction,
	};
	u128 reciprocal = u128_divide(numerator, denominator);
	return adjust(freq, reciprocal.lo);
}

static uint64_t restrict_correction(uint64_t requested_correction)
{
	/* Correction should be in the range 0.99 to 1.01 */
	const uint64_t min_correction = FRAC_ONE - FRAC_ONE_PERCENT;
	const uint64_t max_correction = FRAC_ONE + FRAC_ONE_PERCENT;
	if (requested_correction >= min_correction &&
	    requested_correction <= max_correction) {
		return requested_correction;
	} else {
		return FRAC_ONE;
	}
}

static uint64_t set_lo(uint64_t freq_lo, uint64_t correction, bool apply)
{
	fp_40_24_t corrected_lo = adjust(freq_lo, correction);
	fp_40_24_t achieved_lo = mixer_set_frequency(&mixer, corrected_lo, apply);
	return unadjust(achieved_lo, correction);
}

static uint64_t set_if(uint64_t freq_if, uint64_t correction, bool apply)
{
	fp_40_24_t corrected_if = adjust(freq_if, correction);
	fp_40_24_t achieved_if = max283x_set_frequency(&max283x, corrected_if, apply);
	return unadjust(achieved_if, correction);
}

static uint64_t set_afe_rate(uint64_t afe_rate, uint64_t correction, bool apply)
{
	fp_28_36_t corrected_rate = adjust(afe_rate, correction);
	fp_28_36_t achieved_rate = sample_rate_set(corrected_rate, apply);
	return unadjust(achieved_rate, correction);
}

#define ABSOLUTE_MIN_AFE_RATE  SR_FP_KHZ(200)
#define ABSOLUTE_MAX_AFE_RATE  SR_FP_KHZ(43600)
#define MAX_SUPPORTED_AFE_RATE SR_FP_KHZ(40000)

static inline uint8_t compute_resample_log(
	const radio_config_mode_t config_mode,
	const fp_28_36_t sample_rate,
	const uint64_t requested_n)
{
#ifdef IS_PRALINE
	if (IS_PRALINE) {
		// afe_rate multiplier is 2**n. On the standard and extended
		// precision gateware this is also equivalent to the resampling
		// ratio. On the half-precision gateware it only serves as the
		// afe_rate multiplier as we sample at the full afe_rate without
		// any subsequent sample-rate conversion taking place.
		uint8_t n = 0;
		uint8_t max_n = 0;
		fp_28_36_t afe_rate = 0;

		switch (config_mode) {
		case RADIO_CONFIG_EXT_PRECISION_RX:
		case RADIO_CONFIG_EXT_PRECISION_TX:
			max_n = 7;
			break;
		case RADIO_CONFIG_HALF_PRECISION:
			max_n = 0;
			break;
		case RADIO_CONFIG_STANDARD:
		default:
			max_n = 5;
			break;
		}

		if (requested_n == RADIO_UNSET) {
			/* Find highest supported resampling ratio of at least 2 (n=1). */
			while (((afe_rate * 2) <= MAX_SUPPORTED_AFE_RATE) &&
			       (n < max_n)) {
				n++;
				afe_rate = sample_rate << n;
			}
		} else {
			/* Restrict requested resampling ratio within allowable limits. */
			n = MIN(max_n, requested_n);
			afe_rate = sample_rate << n;
			while ((afe_rate < ABSOLUTE_MIN_AFE_RATE) && (n < max_n)) {
				n++;
				afe_rate <<= 1;
			}
			while ((afe_rate > ABSOLUTE_MAX_AFE_RATE) && (n > 0)) {
				n--;
				afe_rate >>= 1;
			}
		}
		return n;
	}
#endif
	(void) config_mode;
	(void) sample_rate;
	(void) requested_n;
	return 0;
}

#define MIN_MCU_RATE     SR_FP_KHZ(200)
#define MAX_MCU_RATE     SR_FP_KHZ(21800)
#define DEFAULT_MCU_RATE SR_FP_KHZ(10000)

// TODO do we need this for min and default too?
static uint64_t max_mcu_rate(radio_t* radio)
{
#ifdef IS_PRALINE
	if (radio->config_mode == RADIO_CONFIG_HALF_PRECISION) {
		return MAX_MCU_RATE * 2;
	} else {
		return MAX_MCU_RATE;
	}
#endif
	(void) radio;
	return MAX_MCU_RATE;
}

static uint32_t radio_update_sample_rate(radio_t* const radio, uint64_t* bank)
{
	fp_28_36_t rate, afe_rate, previous_rate, previous_afe_rate;
	uint64_t previous_n, requested_n;
	uint8_t n = 0;
	bool new_afe_rate = false;
	bool new_rate = false;
	bool new_n = false;

	const uint64_t requested_rate = bank[RADIO_SAMPLE_RATE];
	const uint64_t requested_correction = bank[RADIO_CLOCK_CORRECTION];

	uint64_t correction = restrict_correction(requested_correction);

	// TODO these depend on the bitstream
	// TODO we really shouldn't be conflating clock rates and sample rates
	// TODO this needs to be developed into a general solution
	// TODO we may even need a radio_limits for the firmware to be honest
	if (requested_rate != RADIO_UNSET) {
		rate = MIN(requested_rate, max_mcu_rate(radio));
		rate = MAX(rate, MIN_MCU_RATE);
	} else {
		rate = radio->config[RADIO_BANK_APPLIED][RADIO_SAMPLE_RATE];
		if (rate == RADIO_UNSET) {
			rate = DEFAULT_MCU_RATE;
		}
	}

	// TODO this is exceedingly dodgy and does not handle the case where there
	// is not yet a tx or rx mode. it simply defaults to rx.
	/*const uint64_t previous_opmode = radio->config[RADIO_BANK_APPLIED][RADIO_OPMODE];
	uint64_t opmode = bank[RADIO_OPMODE];
	if (opmode == RADIO_UNSET) {
		opmode = previous_opmode;
	}
	switch (previous_opmode) {
	case TRANSCEIVER_MODE_TX:
	case TRANSCEIVER_MODE_SS:
		previous_n = radio->config[RADIO_BANK_APPLIED][RADIO_RESAMPLE_TX];
		break;
	default:
		previous_n = radio->config[RADIO_BANK_APPLIED][RADIO_RESAMPLE_RX];
	}
	switch (opmode) {
	case TRANSCEIVER_MODE_TX:
	case TRANSCEIVER_MODE_SS:
		requested_n = bank[RADIO_RESAMPLE_TX];
		n = compute_resample_log(radio->config_mode, rate, requested_n);
		if (n != radio->config[RADIO_BANK_APPLIED][RADIO_RESAMPLE_TX]) {
#ifdef IS_PRALINE
			if (IS_PRALINE) {
				fpga_set_tx_interpolation_ratio(&fpga, n);
			}
#endif
			radio->config[RADIO_BANK_APPLIED][RADIO_RESAMPLE_TX] = n;
		}
		break;
	default:
		requested_n = bank[RADIO_RESAMPLE_RX];
		n = compute_resample_log(radio->config_mode, rate, requested_n);
		if (n != radio->config[RADIO_BANK_APPLIED][RADIO_RESAMPLE_RX]) {
#ifdef IS_PRALINE
			if (IS_PRALINE) {
				fpga_set_rx_decimation_ratio(&fpga, n);
			}
#endif
			radio->config[RADIO_BANK_APPLIED][RADIO_RESAMPLE_RX] = n;
		}
	}*/

	// TODO this is a better solution
	previous_n = radio->config[RADIO_BANK_APPLIED][RADIO_RESAMPLE_RATE];
	requested_n = bank[RADIO_RESAMPLE_RATE];
	n = compute_resample_log(radio->config_mode, rate, requested_n);
	if (n != radio->config[RADIO_BANK_APPLIED][RADIO_RESAMPLE_RATE]) {
#ifdef IS_PRALINE
		if (IS_PRALINE) {
			// TODO this, however, is not great
			fpga_set_rx_decimation_ratio(&fpga, n);
			fpga_set_tx_interpolation_ratio(&fpga, n);
		}
#endif
		radio->config[RADIO_BANK_APPLIED][RADIO_RESAMPLE_RATE] = n;
	}

	new_n = (n != previous_n);
	afe_rate = rate << n;
	radio->config[RADIO_BANK_REQUESTED][RADIO_AFE_RATE] = afe_rate;
	afe_rate = set_afe_rate(afe_rate, correction, false);
	previous_rate = radio->config[RADIO_BANK_APPLIED][RADIO_SAMPLE_RATE];
	if ((previous_n == RADIO_UNSET) || previous_rate == RADIO_UNSET) {
		previous_afe_rate = RADIO_UNSET;
	} else {
		previous_afe_rate = previous_rate << previous_n;
	}
	new_afe_rate = (afe_rate != previous_afe_rate);
	if (new_afe_rate) {
		afe_rate = set_afe_rate(afe_rate, correction, true);
	}
	radio->config[RADIO_BANK_APPLIED][RADIO_AFE_RATE] = afe_rate;

	rate = afe_rate >> n;
	new_rate = (rate != previous_rate);
	if (new_rate) {
		radio->config[RADIO_BANK_APPLIED][RADIO_SAMPLE_RATE] = rate;
	}

	return ((new_afe_rate || new_rate || new_n) << RADIO_SAMPLE_RATE);
}

/*
 * Compute frequency offset in 1/(2**24) Hz for a given rotation. This is an
 * unsigned value that does not indicate direction of frequency shift.
 */
static fp_40_24_t compute_offset(radio_t* const radio, uint64_t opmode, uint64_t rotation)
{
	uint64_t n;
	fp_40_24_t offset = 0;
	const fp_28_36_t mcu_rate = radio->config[RADIO_BANK_APPLIED][RADIO_SAMPLE_RATE];

	// TODO again, same problem that opmode is not always going to be available or correct for the context
	/*switch (opmode) {
	case TRANSCEIVER_MODE_TX:
	case TRANSCEIVER_MODE_SS:
		n = radio->config[RADIO_BANK_APPLIED][RADIO_RESAMPLE_TX];
		break;
	default:
		n = radio->config[RADIO_BANK_APPLIED][RADIO_RESAMPLE_RX];
	}*/
	// TODO this is a better solution
	n = radio->config[RADIO_BANK_APPLIED][RADIO_RESAMPLE_RATE];

	if ((rotation != 0) && (rotation != RADIO_UNSET) && (mcu_rate != RADIO_UNSET) &&
	    (n != RADIO_UNSET)) {
		const fp_40_24_t afe_rate = mcu_rate >> (12 - n);
		if (rotation & 0x80000000) {
			rotation = 0x100000000 - rotation;
		}
		offset = (afe_rate * (rotation >> 24)) >> 8;
	}
	return offset;
}

/*
 * Convert center frequency of analog baseband (as seen by ADC/DAC) to center
 * frequency of digital baseband (as seen by MCU).
 */
static fp_40_24_t digital_from_analog_rf(
	radio_t* const radio,
	const fp_40_24_t arf,
	uint64_t opmode,
	uint64_t rotation)
{
	fp_40_24_t offset = compute_offset(radio, opmode, rotation);
	fp_40_24_t drf = arf;
	if (rotation > 0x80000000) {
		if (offset > arf) {
			drf = offset - arf;
		} else {
			drf = arf - offset;
		}
	} else if ((rotation & 0x7fffffff) > 0) {
		drf = arf + offset;
	}
	return drf;
}

#ifdef IS_PRALINE
/*
 * Convert center frequency of digital baseband (as seen by MCU) to center
 * frequency of analog baseband (as seen by ADC/DAC).
 */
static fp_40_24_t analog_from_digital_rf(
	radio_t* const radio,
	const fp_40_24_t drf,
	uint64_t opmode,
	uint64_t rotation)
{
	fp_40_24_t offset = compute_offset(radio, opmode, rotation);
	fp_40_24_t arf = drf;
	if (rotation > 0x80000000) {
		arf = drf + offset;
	} else if ((rotation & 0x7fffffff) > 0) {
		if (offset > drf) {
			arf = offset - drf;
		} else {
			arf = drf - offset;
		}
	}
	return arf;
}

static const tune_config_t* select_tune_config(uint64_t opmode, fp_40_24_t freq_rf)
{
	const tune_config_t* tune_config;

	switch (opmode) {
	case TRANSCEIVER_MODE_TX:
	case TRANSCEIVER_MODE_SS:
		tune_config = praline_tune_config_tx;
		break;
	case TRANSCEIVER_MODE_RX_SWEEP:
		tune_config = praline_tune_config_rx_sweep;
		break;
	default:
		tune_config = praline_tune_config_rx;
	}
	while ((tune_config->rf_range_end_mhz != 0) || (tune_config->if_mhz != 0)) {
		if ((freq_rf == 0) ||
		    (tune_config->rf_range_end_mhz > (freq_rf / FP_ONE_MHZ))) {
			break;
		}
		tune_config++;
	}

	return tune_config;
}
#endif

static uint32_t radio_update_frequency(radio_t* const radio, uint64_t* bank)
{
	uint32_t changed = 0;
	bool high_lo = false;

	const uint64_t requested_rf = bank[RADIO_FREQUENCY_RF];
	const uint64_t requested_if = bank[RADIO_FREQUENCY_IF];
	const uint64_t requested_lo = bank[RADIO_FREQUENCY_LO];
	const uint64_t requested_img_reject = bank[RADIO_IMAGE_REJECT];
#ifdef IS_PRALINE
	const uint64_t requested_rotation = bank[RADIO_ROTATION];
#endif
	const uint64_t requested_correction = bank[RADIO_CLOCK_CORRECTION];

	const uint64_t applied_rf = radio->config[RADIO_BANK_APPLIED][RADIO_FREQUENCY_RF];
	const uint64_t applied_if = radio->config[RADIO_BANK_APPLIED][RADIO_FREQUENCY_IF];
	const uint64_t applied_lo = radio->config[RADIO_BANK_APPLIED][RADIO_FREQUENCY_LO];
	const uint64_t applied_img_reject =
		radio->config[RADIO_BANK_APPLIED][RADIO_IMAGE_REJECT];
	const uint64_t applied_rotation =
		radio->config[RADIO_BANK_APPLIED][RADIO_ROTATION];
	const uint64_t applied_correction =
		radio->config[RADIO_BANK_APPLIED][RADIO_CLOCK_CORRECTION];

	uint64_t freq_rf = applied_rf;
	uint64_t analog_rf = applied_rf;
	uint64_t freq_if = applied_if;
	uint64_t freq_lo = applied_lo;
	uint64_t img_reject = applied_img_reject;
	uint64_t rotation = applied_rotation;
	uint64_t correction = applied_correction;

	uint64_t opmode = bank[RADIO_OPMODE];
	if (opmode == RADIO_UNSET) {
		opmode = radio->config[RADIO_BANK_APPLIED][RADIO_OPMODE];
	}

	/* Restrict requested settings to valid ranges. */
	if (requested_img_reject != RADIO_UNSET) {
		switch (requested_img_reject) {
		case RF_PATH_FILTER_LOW_PASS:
		case RF_PATH_FILTER_HIGH_PASS:
			img_reject = requested_img_reject;
			break;
		default:
			img_reject = RF_PATH_FILTER_BYPASS;
		}
	}
	correction = restrict_correction(requested_correction);
	if (requested_if != RADIO_UNSET) {
		freq_if = set_if(requested_if, correction, false);
	}
	if (requested_lo != RADIO_UNSET) {
		freq_lo = set_lo(requested_lo, correction, false);
	}
#ifdef IS_PRALINE
	if (IS_PRALINE) {
		if (requested_rotation != RADIO_UNSET) {
			rotation = requested_rotation;
		}
		switch (opmode) {
		case TRANSCEIVER_MODE_RX:
		case TRANSCEIVER_MODE_RX_SWEEP:
			/* Round to nearest supported rotation. */
			rotation = (rotation + 0x20000000) & 0xc0000000;
			if (rotation == 0x80000000) {
				rotation = 0;
			}
			break;
		default:
			rotation = 0;
		}
	}
#endif
#ifdef IS_NOT_PRALINE
	if (IS_NOT_PRALINE) {
		rotation = 0;
	}
#endif

	/* Handle requested RF (auto-tune). */
	if (requested_rf != RADIO_UNSET) {
		if (requested_img_reject == RADIO_UNSET) {
			img_reject = select_img_reject(requested_rf);
		}
		freq_rf = restrict_rf(requested_rf, img_reject);

		/* Look up settings appropriate for requested RF. */
#ifdef IS_PRALINE
		if (IS_PRALINE) {
			const tune_config_t* tune_config =
				select_tune_config(opmode, freq_rf);
			if (radio->config_mode == RADIO_CONFIG_HALF_PRECISION) {
				// RADIO_CONFIG_HALF_PRECISION does not implement quarter shift.
				rotation = 0;
			} else if (requested_rotation == RADIO_UNSET) {
				rotation = (uint64_t) (tune_config->shift) << 30;
			}
			analog_rf =
				analog_from_digital_rf(radio, freq_rf, opmode, rotation);
			if (requested_if == RADIO_UNSET) {
				if (tune_config->if_mhz == 0) {
					freq_if = analog_rf;
				} else {
					freq_if = tune_config->if_mhz * FP_ONE_MHZ;
				}
			}
			high_lo = tune_config->high_lo;
		}
#endif
#ifdef IS_NOT_PRALINE
		if (IS_NOT_PRALINE) {
			/* Use graduated or fixed IF on older platforms. */
			if (requested_if == RADIO_UNSET) {
				freq_if = select_graduated_if(freq_rf, img_reject);
			}
			high_lo = (img_reject == RF_PATH_FILTER_LOW_PASS);
			analog_rf = freq_rf;
		}
#endif

		/* Compute precise LO. This is done first because the mixer LO is set in coarse steps. */
		if (requested_lo == RADIO_UNSET) {
			switch (img_reject) {
			case RF_PATH_FILTER_LOW_PASS:
				if (high_lo) {
					freq_lo = freq_if + analog_rf;
				} else {
					freq_lo = freq_if - analog_rf;
				}
				break;
			case RF_PATH_FILTER_HIGH_PASS:
				freq_lo = analog_rf - freq_if;
				break;
			default:
				freq_lo = RADIO_UNSET;
			}
			if (freq_lo != RADIO_UNSET) {
				freq_lo = set_lo(freq_lo, correction, false);
			}
		}

		/* Recompute IF, compensating for rounding of mixer LO. */
		if (requested_if == RADIO_UNSET) {
			switch (img_reject) {
			case RF_PATH_FILTER_LOW_PASS:
				if (high_lo) {
					freq_if = freq_lo - analog_rf;
				} else {
					freq_if = freq_lo + analog_rf;
				}
				break;
			case RF_PATH_FILTER_HIGH_PASS:
				freq_if = analog_rf - freq_lo;
			}
		}
	}

	/* Apply settings. */
	if ((freq_if != applied_if) && (freq_if != RADIO_UNSET)) {
		freq_if = set_if(freq_if, correction, true);
		radio->config[RADIO_BANK_APPLIED][RADIO_FREQUENCY_IF] = freq_if;
		changed |= (1 << RADIO_FREQUENCY_IF);
	}
	if ((freq_lo != applied_lo) && (freq_lo != RADIO_UNSET)) {
		freq_lo = set_lo(freq_lo, correction, true);
		radio->config[RADIO_BANK_APPLIED][RADIO_FREQUENCY_LO] = freq_lo;
		changed |= (1 << RADIO_FREQUENCY_LO);
	}
	if ((img_reject != applied_img_reject) && (img_reject != RADIO_UNSET)) {
		rf_path_set_filter(&rf_path, img_reject);
		radio->config[RADIO_BANK_APPLIED][RADIO_IMAGE_REJECT] = img_reject;
		changed |= (1 << RADIO_IMAGE_REJECT);
	}
	if ((rotation != applied_rotation) && (rotation != RADIO_UNSET)) {
#ifdef IS_PRALINE
		if (IS_PRALINE) {
			if (radio->config_mode != RADIO_CONFIG_HALF_PRECISION) {
				fpga_set_rx_quarter_shift_mode(&fpga, rotation >> 30);
				//fpga_set_rx_pstep(&fpga, 0xc0);
			}
		}
#endif
		radio->config[RADIO_BANK_APPLIED][RADIO_ROTATION] = rotation;
		changed |= (1 << RADIO_ROTATION);
	}

	/* Compute precise RF. */
	if ((img_reject != RADIO_UNSET) && (freq_if != RADIO_UNSET) &&
	    (rotation != RADIO_UNSET) &&
	    ((freq_lo != RADIO_UNSET) || (img_reject == RF_PATH_FILTER_BYPASS))) {
		switch (img_reject) {
		case RF_PATH_FILTER_LOW_PASS:
			if (freq_lo > freq_if) {
				analog_rf = freq_lo - freq_if;
			} else {
				analog_rf = freq_if - freq_lo;
			}
			break;
		case RF_PATH_FILTER_HIGH_PASS:
			analog_rf = freq_if + freq_lo;
			break;
		default:
			analog_rf = freq_if;
		}
		freq_rf = digital_from_analog_rf(radio, analog_rf, opmode, rotation);
	}
	if ((freq_rf != applied_rf) && (freq_rf != RADIO_UNSET)) {
		radio->config[RADIO_BANK_APPLIED][RADIO_FREQUENCY_RF] = freq_rf;
		changed |= (1 << RADIO_FREQUENCY_RF);
	}
	if ((correction != applied_correction) && (correction != RADIO_UNSET)) {
		radio->config[RADIO_BANK_APPLIED][RADIO_CLOCK_CORRECTION] = correction;
		changed |= (1 << RADIO_CLOCK_CORRECTION);
	}

	return changed;
}

static uint32_t auto_bandwidth(radio_t* const radio, uint64_t opmode)
{
	uint32_t offset_hz = 0;
	uint64_t rotation = radio->config[RADIO_BANK_APPLIED][RADIO_ROTATION];

	uint32_t sample_rate_hz = DEFAULT_MCU_RATE / SR_FP_ONE_HZ;
	if (radio->config[RADIO_BANK_APPLIED][RADIO_SAMPLE_RATE] != RADIO_UNSET) {
		sample_rate_hz = radio->config[RADIO_BANK_APPLIED][RADIO_SAMPLE_RATE] /
			SR_FP_ONE_HZ;
	}

	const fp_40_24_t offset = compute_offset(radio, opmode, rotation);
	offset_hz = offset >> 24;

	const uint32_t bb_bandwidth = (sample_rate_hz * 3) / 4;
	const uint32_t lpf_bandwidth = bb_bandwidth + offset_hz * 2;

	radio->config[RADIO_BANK_APPLIED][RADIO_BB_BANDWIDTH_TX] = bb_bandwidth;
	radio->config[RADIO_BANK_APPLIED][RADIO_BB_BANDWIDTH_RX] = bb_bandwidth;

	return lpf_bandwidth;
}

static uint32_t radio_update_bandwidth(radio_t* const radio, uint64_t* bank)
{
	uint32_t changed = 0;

	uint64_t opmode = bank[RADIO_OPMODE];
	if (opmode == RADIO_UNSET) {
		opmode = radio->config[RADIO_BANK_APPLIED][RADIO_OPMODE];
	}

#ifdef IS_PRALINE
	if (IS_PRALINE) {
		/* Praline legacy mode always sets baseband bandwidth automatically. */
		(void) bank;
		uint32_t lpf_bandwidth = auto_bandwidth(radio, opmode);

		if (radio->config[RADIO_BANK_APPLIED][RADIO_XCVR_TX_LPF] !=
		    lpf_bandwidth) {
			max283x_set_lpf_bandwidth(
				&max283x,
				MAX283x_MODE_TX,
				lpf_bandwidth);
			radio->config[RADIO_BANK_APPLIED][RADIO_XCVR_TX_LPF] =
				lpf_bandwidth;
			changed |= (1 << RADIO_XCVR_TX_LPF);
		}
		if (radio->config[RADIO_BANK_APPLIED][RADIO_XCVR_RX_LPF] !=
		    lpf_bandwidth) {
			max283x_set_lpf_bandwidth(
				&max283x,
				MAX283x_MODE_RX,
				lpf_bandwidth);
			radio->config[RADIO_BANK_APPLIED][RADIO_XCVR_RX_LPF] =
				lpf_bandwidth;
			changed |= (1 << RADIO_XCVR_RX_LPF);
		}
		bool narrow_lpf_enable = false;
		bool applied_narrow_lpf_enable =
			radio->config[RADIO_BANK_APPLIED][RADIO_RX_NARROW_LPF];
		if (lpf_bandwidth <= 1750000) {
			narrow_lpf_enable = true;
		}
		if (applied_narrow_lpf_enable != narrow_lpf_enable) {
			narrowband_filter_set(narrow_lpf_enable);
			radio->config[RADIO_BANK_APPLIED][RADIO_RX_NARROW_LPF] =
				narrow_lpf_enable;
			changed |= (1 << RADIO_RX_NARROW_LPF);
		}
		/* Always set HPF bandwidth to 30 kHz for now. */
		const max283x_rx_hpf_freq_t hpf_bandwidth = MAX283x_RX_HPF_30_KHZ;
		if (radio->config[RADIO_BANK_APPLIED][RADIO_XCVR_RX_HPF] !=
		    hpf_bandwidth) {
			max283x_set_rx_hpf_frequency(&max283x, hpf_bandwidth);
			radio->config[RADIO_BANK_APPLIED][RADIO_XCVR_RX_HPF] =
				hpf_bandwidth;
			changed |= (1 << RADIO_XCVR_RX_HPF);
		}
	}
#endif
#ifdef IS_NOT_PRALINE
	if (IS_NOT_PRALINE) {
		uint64_t lpf_bandwidth;
		lpf_bandwidth = bank[RADIO_XCVR_TX_LPF];
		if (lpf_bandwidth == RADIO_UNSET) {
			lpf_bandwidth = bank[RADIO_XCVR_RX_LPF];
		}
		if (lpf_bandwidth == RADIO_UNSET) {
			lpf_bandwidth = bank[RADIO_BB_BANDWIDTH_TX];
		}
		if (lpf_bandwidth == RADIO_UNSET) {
			lpf_bandwidth = bank[RADIO_BB_BANDWIDTH_RX];
		}
		if (lpf_bandwidth == RADIO_UNSET) {
			lpf_bandwidth =
				radio->config[RADIO_BANK_APPLIED][RADIO_XCVR_TX_LPF];
		}
		if (lpf_bandwidth == RADIO_UNSET) {
			lpf_bandwidth = auto_bandwidth(radio, opmode);
		}

		if (radio->config[RADIO_BANK_APPLIED][RADIO_XCVR_TX_LPF] !=
		    lpf_bandwidth) {
			max283x_set_lpf_bandwidth(
				&max283x,
				MAX283x_MODE_TX,
				lpf_bandwidth);
			radio->config[RADIO_BANK_APPLIED][RADIO_BB_BANDWIDTH_RX] =
				lpf_bandwidth;
			radio->config[RADIO_BANK_APPLIED][RADIO_BB_BANDWIDTH_TX] =
				lpf_bandwidth;
			radio->config[RADIO_BANK_APPLIED][RADIO_XCVR_TX_LPF] =
				lpf_bandwidth;
			radio->config[RADIO_BANK_APPLIED][RADIO_XCVR_RX_LPF] =
				lpf_bandwidth;
			changed |=
				((1 << RADIO_BB_BANDWIDTH_RX) |
				 (1 << RADIO_BB_BANDWIDTH_TX) | (1 << RADIO_XCVR_TX_LPF) |
				 (1 << RADIO_XCVR_RX_LPF));
		}
	}
#endif
	return changed;
}

#define DEFAULT_GAIN_RF (0)
#define DEFAULT_GAIN_IF (16)
#define DEFAULT_GAIN_BB (12)

static uint32_t radio_update_gain(radio_t* const radio, uint64_t* bank)
{
	uint32_t changed = 0;
	uint64_t gain, tx_rf_gain, rx_rf_gain;
	uint64_t opmode = bank[RADIO_OPMODE];
	if (opmode == RADIO_UNSET) {
		opmode = radio->config[RADIO_BANK_APPLIED][RADIO_OPMODE];
	}

	/*
	 * Because control signals are shared by the two RF amps, the setting
	 * for the active amp is reapplied at every opportunity. This ensures
	 * override of any setting from a previous operating mode.
	 */
	switch (opmode) {
	case TRANSCEIVER_MODE_TX:
	case TRANSCEIVER_MODE_SS:
		tx_rf_gain = bank[RADIO_GAIN_TX_RF];
		if (tx_rf_gain == RADIO_UNSET) {
			tx_rf_gain = DEFAULT_GAIN_RF;
		}
		rf_path_set_lna(&rf_path, tx_rf_gain);
		rx_rf_gain = 0;
		break;
	case TRANSCEIVER_MODE_RX:
	case TRANSCEIVER_MODE_RX_SWEEP:
		rx_rf_gain = bank[RADIO_GAIN_RX_RF];
		if (rx_rf_gain == RADIO_UNSET) {
			rx_rf_gain = DEFAULT_GAIN_RF;
		}
		rf_path_set_lna(&rf_path, rx_rf_gain);
		tx_rf_gain = 0;
		break;
	default:
		rf_path_set_lna(&rf_path, 0);
		tx_rf_gain = 0;
		rx_rf_gain = 0;
	}
	if (radio->config[RADIO_BANK_APPLIED][RADIO_GAIN_TX_RF] != tx_rf_gain) {
		radio->config[RADIO_BANK_APPLIED][RADIO_GAIN_TX_RF] = tx_rf_gain;
		changed |= (1 << RADIO_GAIN_TX_RF);
	}
	if (radio->config[RADIO_BANK_APPLIED][RADIO_GAIN_RX_RF] != rx_rf_gain) {
		radio->config[RADIO_BANK_APPLIED][RADIO_GAIN_RX_RF] = rx_rf_gain;
		changed |= (1 << RADIO_GAIN_RX_RF);
	}

	gain = bank[RADIO_GAIN_TX_IF];
	if ((gain != RADIO_UNSET) &&
	    (gain != radio->config[RADIO_BANK_APPLIED][RADIO_GAIN_TX_IF])) {
		max283x_set_txvga_gain(&max283x, gain);
		radio->config[RADIO_BANK_APPLIED][RADIO_GAIN_TX_IF] = gain;
		changed |= (1 << RADIO_GAIN_TX_IF);
	} else if (radio->config[RADIO_BANK_APPLIED][RADIO_GAIN_TX_IF] == RADIO_UNSET) {
		max283x_set_txvga_gain(&max283x, DEFAULT_GAIN_IF);
		radio->config[RADIO_BANK_APPLIED][RADIO_GAIN_TX_IF] = DEFAULT_GAIN_IF;
		changed |= (1 << RADIO_GAIN_TX_IF);
	}

	gain = bank[RADIO_GAIN_RX_IF];
	if ((gain != RADIO_UNSET) &&
	    (gain != radio->config[RADIO_BANK_APPLIED][RADIO_GAIN_RX_IF])) {
		max283x_set_lna_gain(&max283x, gain);
		radio->config[RADIO_BANK_APPLIED][RADIO_GAIN_RX_IF] = gain;
		changed |= (1 << RADIO_GAIN_RX_IF);
	} else if (radio->config[RADIO_BANK_APPLIED][RADIO_GAIN_RX_IF] == RADIO_UNSET) {
		max283x_set_lna_gain(&max283x, DEFAULT_GAIN_IF);
		radio->config[RADIO_BANK_APPLIED][RADIO_GAIN_RX_IF] = DEFAULT_GAIN_IF;
		changed |= (1 << RADIO_GAIN_RX_IF);
	}

	gain = bank[RADIO_GAIN_RX_BB];
	if ((gain != RADIO_UNSET) &&
	    (gain != radio->config[RADIO_BANK_APPLIED][RADIO_GAIN_RX_BB])) {
		max283x_set_vga_gain(&max283x, gain);
		radio->config[RADIO_BANK_APPLIED][RADIO_GAIN_RX_BB] = gain;
		changed |= (1 << RADIO_GAIN_RX_BB);
	} else if (radio->config[RADIO_BANK_APPLIED][RADIO_GAIN_RX_BB] == RADIO_UNSET) {
		max283x_set_vga_gain(&max283x, DEFAULT_GAIN_BB);
		radio->config[RADIO_BANK_APPLIED][RADIO_GAIN_RX_BB] = DEFAULT_GAIN_BB;
		changed |= (1 << RADIO_GAIN_RX_BB);
	}

	return changed;
}

static uint32_t radio_update_bias_tee(radio_t* const radio, uint64_t* bank)
{
	if (detected_platform() == BOARD_ID_JAWBREAKER) {
		return 0;
	}

	const uint64_t requested = bank[RADIO_BIAS_TEE];
	const bool enable = requested;

	if (requested == RADIO_UNSET) {
		return 0;
	}

	if (radio->config[RADIO_BANK_APPLIED][RADIO_BIAS_TEE] == (uint64_t) enable) {
		return 0;
	}

	rf_path_set_antenna(&rf_path, enable);
	radio->config[RADIO_BANK_APPLIED][RADIO_BIAS_TEE] = enable;
	return (1 << RADIO_BIAS_TEE);
}

static uint32_t radio_update_trigger(radio_t* const radio, uint64_t* bank)
{
	const uint64_t requested = bank[RADIO_TRIGGER];
	bool enable = requested;

	if (requested == RADIO_UNSET) {
		enable = false;
	}

	if (radio->config[RADIO_BANK_APPLIED][RADIO_TRIGGER] == (uint64_t) enable) {
		return 0;
	}

	trigger_enable(enable);
	radio->config[RADIO_BANK_APPLIED][RADIO_TRIGGER] = enable;
	return (1 << RADIO_TRIGGER);
}

static uint32_t radio_update_dc_block(radio_t* const radio, uint64_t* bank)
{
#ifdef IS_PRALINE
	if (IS_PRALINE) {
		const uint64_t requested = bank[RADIO_DC_BLOCK];
		bool enable = requested;

		if (radio->config[RADIO_BANK_APPLIED][RADIO_DC_BLOCK] ==
		    (uint64_t) enable) {
			return 0;
		}

		fpga_set_rx_dc_block_enable(&fpga, enable);
		radio->config[RADIO_BANK_APPLIED][RADIO_DC_BLOCK] = enable;
		return (1 << RADIO_DC_BLOCK);
	}
#endif

	(void) radio;
	(void) bank;
	return false;
}

bool radio_update(radio_t* const radio)
{
	p20_set(6, 1);
	uint64_t tmp_bank[RADIO_NUM_REGS];
	nvic_disable_irq(NVIC_USB0_IRQ);
	uint32_t dirty = radio->regs_dirty;
	uint32_t changed = 0;
	if (dirty == 0) {
		nvic_enable_irq(NVIC_USB0_IRQ);
		p20_set(6, 0);
		return false;
	}
	p20_set(7, 1);
	memcpy(&tmp_bank[0], &(radio->config[RADIO_BANK_REQUESTED][0]), sizeof(tmp_bank));
	//radio->regs_dirty = 0;
	nvic_enable_irq(NVIC_USB0_IRQ);

	if ((dirty & RADIO_REG_GROUP_RATE) ||
	    ((detected_platform() == BOARD_ID_PRALINE) &&
	     (dirty & (1 << RADIO_OPMODE)))) {
		changed |= radio_update_sample_rate(radio, &tmp_bank[0]);
	}
	if ((dirty & RADIO_REG_GROUP_FREQ) ||
	    ((detected_platform() == BOARD_ID_PRALINE) &&
	     ((changed & RADIO_REG_GROUP_RATE) || (dirty & (1 << RADIO_OPMODE))))) {
		changed |= radio_update_frequency(radio, &tmp_bank[0]);
	}
	if ((dirty & RADIO_REG_GROUP_BW) ||
	    ((detected_platform() == BOARD_ID_PRALINE) &&
	     (changed & (RADIO_REG_GROUP_RATE | RADIO_REG_GROUP_FREQ)))) {
		changed |= radio_update_bandwidth(radio, &tmp_bank[0]);
	}
	if (dirty & (RADIO_REG_GROUP_GAIN | (1 << RADIO_OPMODE))) {
		changed |= radio_update_gain(radio, &tmp_bank[0]);
	}
	if (dirty & ((1 << RADIO_BIAS_TEE) | (1 << RADIO_OPMODE))) {
		changed |= radio_update_bias_tee(radio, &tmp_bank[0]);
	}
	if (dirty & (1 << RADIO_TRIGGER)) {
		changed |= radio_update_trigger(radio, &tmp_bank[0]);
	}
	if (dirty & (1 << RADIO_DC_BLOCK)) {
		changed |= radio_update_dc_block(radio, &tmp_bank[0]);
	}
	if (dirty & (1 << RADIO_OPMODE)) {
		changed |= radio_update_direction(radio, &tmp_bank[0]);
	}

	if (radio->update_cb) {
		radio->update_cb(changed);
	}

	radio->regs_dirty = 0;
	p20_set(7, 0);
	//nvic_enable_irq(NVIC_USB0_IRQ);

	p20_set(6, 0);
	return (changed != 0);
}

void radio_switch_opmode(radio_t* const radio, const transceiver_mode_t mode)
{
	radio_register_bank_t source_bank;
	uint64_t value, previous;

	switch (mode) {
	case TRANSCEIVER_MODE_RX_SWEEP:
	case TRANSCEIVER_MODE_RX:
		source_bank = RADIO_BANK_RX;
		break;
	case TRANSCEIVER_MODE_TX:
	case TRANSCEIVER_MODE_SS:
		source_bank = RADIO_BANK_TX;
		break;
	default:
		source_bank = RADIO_BANK_IDLE;
	}

	nvic_disable_irq(NVIC_USB0_IRQ);
	for (uint8_t reg = 0; reg < RADIO_NUM_REGS; reg++) {
		value = radio->config[source_bank][reg];
		previous = radio->config[RADIO_BANK_REQUESTED][reg];
		if ((value != RADIO_UNSET) && (value != previous)) {
			radio->config[RADIO_BANK_REQUESTED][reg] = value;
			mark_dirty(radio, reg);
		}
	}

	radio->config[RADIO_BANK_REQUESTED][RADIO_OPMODE] = mode;
	mark_dirty(radio, RADIO_OPMODE);
	nvic_enable_irq(NVIC_USB0_IRQ);
	radio_update(radio);
}

bool radio_set_config_mode(radio_t* const radio, const radio_config_mode_t mode)
{
	// Check if the requested mode is supported.
	switch (mode) {
	case RADIO_CONFIG_STANDARD:
		// supported on all boards
		break;
#ifdef IS_PRALINE
	case RADIO_CONFIG_HALF_PRECISION:
	case RADIO_CONFIG_EXT_PRECISION_RX:
	case RADIO_CONFIG_EXT_PRECISION_TX:
		// only supported on praline
		if (!IS_PRALINE) {
			return false;
		}
		break;
#endif
	default:
		return false;
	}

	// Don't do anything if we're already in the requested mode.
	if (mode == radio->config_mode) {
		return true;
	}

#if defined(IS_PRALINE) && !(defined(DFU_MODE) || defined(RAM_MODE))
	if (IS_PRALINE) {
		fpga_bitstream_index_t bitstream_index;
		switch (mode) {
		case RADIO_CONFIG_STANDARD:
			bitstream_index = FPGA_BITSTREAM_STANDARD;
			break;
		case RADIO_CONFIG_HALF_PRECISION:
			bitstream_index = FPGA_BITSTREAM_HALFPREC;
			break;
		case RADIO_CONFIG_EXT_PRECISION_RX:
			bitstream_index = FPGA_BITSTREAM_EXTPREC_RX;
			break;
		case RADIO_CONFIG_EXT_PRECISION_TX:
			bitstream_index = FPGA_BITSTREAM_EXTPREC_TX;
			break;
		default:
			return false;
		}

		// Reset radio state.
		for (uint8_t reg = 0; reg < RADIO_NUM_REGS; reg++) {
			radio_reg_write(radio, RADIO_BANK_APPLIED, reg, RADIO_UNSET);
			radio_reg_write(radio, RADIO_BANK_REQUESTED, reg, RADIO_UNSET);
		}

		// Load bitstream.
		extern struct fpga_loader_t fpga_loader;
		if (!fpga_image_load(&fpga_loader, bitstream_index)) {
			return false;
		}
	}
#endif

	// Update radio config mode.
	radio->config_mode = mode;

	return true;
}

bool radio_supports_opmode(radio_t* const radio, transceiver_mode_t opmode)
{
#ifndef IS_PRALINE
	(void) opmode;
#endif

	switch (radio->config_mode) {
	case RADIO_CONFIG_STANDARD:
		// Standard config supports all operating modes.
		return true;
#ifdef IS_PRALINE
	case RADIO_CONFIG_EXT_PRECISION_RX:
		return (opmode == TRANSCEIVER_MODE_OFF) ||
			(opmode == TRANSCEIVER_MODE_RX) ||
			(opmode == TRANSCEIVER_MODE_RX_SWEEP);
	case RADIO_CONFIG_EXT_PRECISION_TX:
		return (opmode == TRANSCEIVER_MODE_OFF) ||
			(opmode == TRANSCEIVER_MODE_TX) ||
			(opmode == TRANSCEIVER_MODE_SS);
	case RADIO_CONFIG_HALF_PRECISION:
		// Half-precision config supports all operating modes.
		return true;
#endif
	default:
		return false;
	}
}

bool radio_supports_register(radio_t* const radio, radio_register_t reg)
{
	uint64_t unsupported = 0;

	switch (radio->config_mode) {
	case RADIO_CONFIG_STANDARD:
		// Standard config supports all registers, for now.
		return true;
#ifdef IS_PRALINE
	case RADIO_CONFIG_EXT_PRECISION_RX:
		unsupported = (1 << RADIO_RESAMPLE_TX) | (1 << RADIO_GAIN_TX_RF) |
			(1 << RADIO_GAIN_TX_IF) | (1 << RADIO_BB_BANDWIDTH_TX) |
			(1 << RADIO_XCVR_TX_LPF);
		break;
	case RADIO_CONFIG_EXT_PRECISION_TX:
		unsupported = (1 << RADIO_ROTATION) | (1 << RADIO_RESAMPLE_RX) |
			(1 << RADIO_GAIN_RX_RF) | (1 << RADIO_GAIN_RX_IF) |
			(1 << RADIO_GAIN_RX_BB) | (1 << RADIO_BB_BANDWIDTH_RX) |
			(1 << RADIO_XCVR_RX_LPF) | (1 << RADIO_XCVR_RX_HPF) |
			(1 << RADIO_RX_NARROW_LPF);
		break;
	case RADIO_CONFIG_HALF_PRECISION:
		// Half-precision config supports all registers, for now.
		unsupported = (1 << RADIO_ROTATION) | (1 << RADIO_RESAMPLE_RX) |
			(1 << RADIO_RESAMPLE_TX) | (1 << RADIO_RESAMPLE_RATE);
		return true;
#endif
	default:
		return false;
	}

	return ((1 << reg) & unsupported) == 0;
}
