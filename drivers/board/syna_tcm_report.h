/*
 * Synaptics TouchComm ("TCM"), the protocol of the S3908 and its relatives, as far as board/syna_tcm.c speaks it: a
 * message's header, and a touch report made into fingers by the report's own description (the touch report
 * configuration the chip gives on command 0x25). For board/syna_tcm.c and the host's tests.
 *
 * Remembered from Synaptics' TCM driver for Android (synaptics_tcm_core.h, synaptics_tcm_touch.c), NOT checked
 * against a data sheet:
 *
 *   a message read     0xa5, a status or report code, the payload's length (16 bits, little-endian), the payload,
 *                      and one byte of padding, 0x5a
 *   a command written  its code, the payload's length (16 bits, little-endian), the payload
 *   a touch report     a stream of bit fields, least significant bit first, laid out as the configuration says: a
 *                      list of entries, each a code and (but for codes 0 to 4) the field's width in bits
 */
#ifndef _HAKIOS_SYNA_TCM_REPORT_H
#define _HAKIOS_SYNA_TCM_REPORT_H

#include <stdbool.h>
#include <stdint.h>

#define TCM_MARKER              0xa5
#define TCM_PADDING             0x5a

/* status codes (answers to commands) */
#define TCM_STATUS_IDLE         0x00
#define TCM_STATUS_OK           0x01
#define TCM_STATUS_BUSY         0x02
#define TCM_STATUS_CONTINUED    0x03
#define TCM_STATUS_ERROR        0x0f
#define TCM_STATUS_INVALID      0xff
/* report codes (sent by the chip by itself); 0x10 and above */
#define TCM_REPORT_IDENTIFY     0x10
#define TCM_REPORT_TOUCH        0x11

/* the only commands board/syna_tcm.c sends: each reads something or starts the firmware already in the chip */
#define TCM_CMD_IDENTIFY        0x02
#define TCM_CMD_RUN_APP         0x14
#define TCM_CMD_GET_APP_INFO    0x20
#define TCM_CMD_GET_REPORT_CFG  0x25

/* the identify report's mode byte */
#define TCM_MODE_APPLICATION    0x01
#define TCM_MODE_BOOTLOADER     0x0b

/* a touch report's configuration codes */
enum {
	TCM_CFG_END = 0,
	TCM_CFG_FOREACH_ACTIVE_OBJECT = 1,
	TCM_CFG_FOREACH_OBJECT = 2,
	TCM_CFG_FOREACH_END = 3,
	TCM_CFG_PAD_TO_NEXT_BYTE = 4,
	TCM_CFG_TIMESTAMP = 5,
	TCM_CFG_OBJECT_INDEX = 6,
	TCM_CFG_OBJECT_CLASSIFICATION = 7,
	TCM_CFG_OBJECT_X = 8,
	TCM_CFG_OBJECT_Y = 9,
	TCM_CFG_NUM_ACTIVE_OBJECTS = 24,
};

/* an object's classification: 0 none (lifted); 1 finger, 2 gloved finger, 3 stylus, 5 small object: down */
#define TCM_CLASS_DOWN(c)       ((c) == 1 || (c) == 2 || (c) == 3 || (c) == 5)

#define SYNA_TCM_OBJECTS        10      /* the fingers this file keeps: the S3908 reports ten */

struct syna_tcm_frame {
	uint32_t active;                /* bit n: object n is down */
	uint16_t x[SYNA_TCM_OBJECTS], y[SYNA_TCM_OBJECTS];
};

/* `bits' bits (at most 32) of `report' from bit `offset' on, least significant first; 0 past its end */
static inline uint32_t
syna_tcm_bits(const uint8_t *report, unsigned length, unsigned offset, unsigned bits)
{
	uint32_t value = 0;

	for (unsigned i = 0; i < bits && i < 32; i++) {
		unsigned at = offset + i;

		if (at / 8 < length && (report[at / 8] >> (at % 8) & 1)) {
			value |= 1u << i;
		}
	}
	return value;
}

/*
 * A touch report made into fingers by its configuration. False -- and *frame left alone -- for a configuration this
 * file cannot follow or a report that does not fit it: a coordinate past the largest, an index past the objects.
 */
static inline bool
syna_tcm_decode(const uint8_t *config, unsigned config_length, const uint8_t *report, unsigned length,
    unsigned max_x, unsigned max_y, struct syna_tcm_frame *frame)
{
	struct syna_tcm_frame result = { 0 };
	unsigned idx = 0, offset = 0, object = 0, loop_start = 0, objects_done = 0, active_count = 0, steps = 0;
	unsigned classification[SYNA_TCM_OBJECTS] = { 0 };
	bool in_loop = false, active_only = false, count_known = false;

	if (config_length == 0 || max_x == 0 || max_y == 0) {
		return false;
	}
	while (idx < config_length) {
		unsigned code = config[idx++], bits = 0;
		uint32_t value = 0;

		if (++steps > 4096) {
			return false;           /* (a configuration that loops for ever) */
		}
		switch (code) {
		case TCM_CFG_END:
			idx = config_length;
			continue;
		case TCM_CFG_FOREACH_ACTIVE_OBJECT:
		case TCM_CFG_FOREACH_OBJECT:
			object = 0;
			objects_done = 0;
			loop_start = idx;
			in_loop = true;
			active_only = code == TCM_CFG_FOREACH_ACTIVE_OBJECT;
			continue;
		case TCM_CFG_FOREACH_END:
			if (!in_loop) {
				return false;
			}
			objects_done++;
			if (active_only) {
				if (count_known ? objects_done < active_count : offset < length * 8) {
					idx = loop_start;
				}
			} else if (++object < SYNA_TCM_OBJECTS) {
				idx = loop_start;
			}
			if (idx != loop_start) {
				in_loop = false;
			}
			continue;
		case TCM_CFG_PAD_TO_NEXT_BYTE:
			offset = (offset + 7) / 8 * 8;
			continue;
		default:
			break;
		}
		if (idx >= config_length) {
			return false;
		}
		bits = config[idx++];
		value = syna_tcm_bits(report, length, offset, bits);
		offset += bits;
		/* (a loop over the active objects that has run past the report: the last pass was padding, not an object) */
		if (in_loop && active_only && !count_known && offset > length * 8) {
			break;
		}
		switch (code) {
		case TCM_CFG_OBJECT_INDEX:
			object = value;
			if (object >= SYNA_TCM_OBJECTS) {
				return false;
			}
			break;
		case TCM_CFG_OBJECT_CLASSIFICATION:
			if (object < SYNA_TCM_OBJECTS) {
				classification[object] = value;
			}
			break;
		case TCM_CFG_OBJECT_X:
			if (object < SYNA_TCM_OBJECTS) {
				result.x[object] = (uint16_t)value;
			}
			break;
		case TCM_CFG_OBJECT_Y:
			if (object < SYNA_TCM_OBJECTS) {
				result.y[object] = (uint16_t)value;
			}
			break;
		case TCM_CFG_NUM_ACTIVE_OBJECTS:
			active_count = value;
			count_known = true;
			if (active_count == 0 && idx < config_length && config[idx] == TCM_CFG_FOREACH_ACTIVE_OBJECT) {
				/* no object: the loop that follows is skipped to its end */
				unsigned depth = 0;

				while (idx < config_length) {
					unsigned c = config[idx++];

					if (c == TCM_CFG_FOREACH_ACTIVE_OBJECT || c == TCM_CFG_FOREACH_OBJECT) {
						depth++;
					} else if (c == TCM_CFG_FOREACH_END) {
						if (--depth == 0) {
							break;
						}
					} else if (c > TCM_CFG_PAD_TO_NEXT_BYTE) {
						idx++;
					} else if (c == TCM_CFG_END) {
						idx = config_length;
					}
				}
			}
			break;
		default:
			break;
		}
	}
	for (unsigned n = 0; n < SYNA_TCM_OBJECTS; n++) {
		if (!TCM_CLASS_DOWN(classification[n])) {
			continue;
		}
		if (result.x[n] > max_x || result.y[n] > max_y) {
			return false;
		}
		result.active |= 1u << n;
	}
	*frame = result;
	return true;
}

#endif /* _HAKIOS_SYNA_TCM_REPORT_H */
