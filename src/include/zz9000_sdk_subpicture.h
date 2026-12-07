/*
 * Subpicture layer of a ZZ9000 media session (SDK opcodes 0x0b0f SUBPICTURE
 * and 0x0b10 REFRESH): the card's core-0 layer manager, sdk_media_layer.c,
 * ported to the emulator. The firmware's engine (sdk_media_subpicture.c, in
 * external/zz9000_subpicture) does the parsing, selection, decoding and
 * blending; this class owns the units, timelines, decode cache and held
 * picture that the card keeps in card-pool blocks.
 *
 * The card resolves a picture on core 0, composes it on core 1 and only then
 * applies the selection's latches. The emulator composes before it answers,
 * so one picture is: resolve_present() or resolve_refresh(), then capture()
 * and blend_init() while the picture is drawn, then commit() and shown().
 * A picture dropped between resolve and commit changes nothing.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef AMIBERRY_ZZ9000_SDK_SUBPICTURE_H
#define AMIBERRY_ZZ9000_SDK_SUBPICTURE_H

#include "../../external/zz9000_subpicture/sdk_media_subpicture.h"

#include <cstdint>
#include <vector>

namespace zz9000_sdk {
namespace subpicture {

// Opcodes and the opcode count that advertises them.
constexpr uint16_t op_subpicture = 0x0b0f;
constexpr uint16_t op_refresh = 0x0b10;
constexpr uint32_t video_opcode_count = 17;

// SDKMediaSessionSubpicturePayload.command.
constexpr uint32_t cmd_config = 1;
constexpr uint32_t cmd_clut = 2;
constexpr uint32_t cmd_highlight = 3;
constexpr uint32_t cmd_unit = 4;
constexpr uint32_t cmd_clear = 5;

constexpr uint32_t source_off = 0;
constexpr uint32_t source_stream = 1;
constexpr uint32_t source_host = 2;
constexpr uint32_t format_dvd_spu = 1;
constexpr uint32_t format_index8 = 2;
constexpr uint32_t flag_forced_only = 1u << 0;
constexpr uint32_t flag_hold_last = 1u << 1;
constexpr uint32_t flag_filter = 1u << 2;
constexpr uint32_t highlight_off = 1u << 0;
constexpr uint32_t unit_replace = 1u << 0;
constexpr uint32_t fragment_max = 65536;
constexpr uint64_t pts_all_ones = 0xffffffffffffffffull;

// Main-result flags.
constexpr uint32_t result_shown = 1u << 17;
constexpr uint32_t result_pts_jump = 1u << 18;

// Status page 7.
constexpr uint32_t status_page = 7;
constexpr uint32_t status_configured = 1u << 0;
constexpr uint32_t status_showing = 1u << 1;
constexpr uint32_t status_highlight = 1u << 2;
constexpr uint32_t status_held_copy = 1u << 3;
constexpr uint32_t status_not_drawn = 1u << 4;
constexpr uint32_t status_nomem = 1u << 5;
constexpr uint32_t status_pts_unknown = 1u << 6;
constexpr uint32_t support_source_host = 1u << 1;
constexpr uint32_t support_dvd_spu = 1u << 8;
constexpr uint32_t support_index8 = 1u << 9;
constexpr uint32_t support_forced_only = 1u << 16;
constexpr uint32_t support_hold_last = 1u << 17;
constexpr uint32_t support_filter = 1u << 18;
constexpr uint32_t supported = support_source_host | support_dvd_spu |
	support_index8 | support_forced_only | support_hold_last | support_filter;

// What was drawn on a picture (the card's SDK_MEDIA_LAYER_SHOWN_*).
constexpr uint32_t shown_unit = 1u << 0;
constexpr uint32_t shown_highlight = 1u << 1;
constexpr uint32_t shown_not_drawn = 1u << 2;

// The card pool refuses a block it cannot fit; the emulator refuses units
// and held pictures above this size with NO_MEMORY / NOMEM the same way.
constexpr uint32_t block_limit = 16u * 1024 * 1024;

// A planar 4:2:0 picture.
struct Planes {
	uint32_t width = 0, height = 0;
	const uint8_t *y = nullptr, *cb = nullptr, *cr = nullptr;
	uint32_t y_pitch = 0, chroma_pitch = 0;
};

// What one picture shows, resolved without side effects.
struct Compose {
	bool valid = false;       // the session has a layer
	bool unit = false;        // a unit is selected and drawable
	bool highlight = false;   // its highlight applies
	bool capture = false;     // copy this picture into the held block
	bool held_source = false; // the picture is the held block (REFRESH)
	bool shown = false;       // the reply's SUBPICTURE_SHOWN
	bool refresh = false;
	bool filter = false;      // area-averaged scaling (CONFIG's FILTER)
	SDKSubpicSelection sel{};
	uint32_t unit_serial = 0;
	uint32_t state_index = 0;
	uint8_t format = 0;
	bool unit_start_known = false;
	uint64_t unit_start = 0;
	SDKSubpicState state{};
	SDKSubpicColor clut[16]{};
	SDKSubpicHighlight hl{};
};

class Layer {
public:
	Layer() { reset(); }

	// Drops everything: the session ended or was replaced.
	void reset();
	bool configured() const { return configured_; }
	bool hold_last() const { return configured_ && hold_last_; }

	// The commands; each returns an SDK status. `data` holds the 64 CLUT
	// bytes or the arg[2] fragment bytes, already range-checked by the
	// caller. BUSY means a timeline or the unit queue is full and nothing
	// was changed.
	uint16_t config(const uint32_t arg[10], uint32_t coded_w, uint32_t coded_h);
	uint16_t clut(const uint32_t arg[10], const uint8_t *data);
	uint16_t highlight(const uint32_t arg[10]);
	uint16_t unit(const uint32_t arg[10], const uint8_t *data);
	uint16_t clear(const uint32_t arg[10]);
	// A UNIT fragment the card could not read ends the partial unit.
	void drop_partial();

	// Per picture. `known`/`pts` are the picture's raw PTS; w x h is the
	// coded size; `can_draw` the output's prediction that it can draw.
	Compose resolve_present(bool known, uint64_t pts, uint32_t w, uint32_t h,
	                        bool can_draw);
	Compose resolve_refresh(bool can_draw);
	// HOLD_LAST is set and a capture was made.
	bool refresh_ready() const;
	// Copies the unblended picture into the held block. False when it does
	// not have the size the block was made for.
	bool capture(const Compose &c, const Planes &picture);
	// The held block as a picture.
	bool held_planes(Planes &out) const;
	// Prepares the blend of the selected unit for a target_w x target_h
	// picture. False when the picture shows no unit (or the unit does not
	// decode); the blend then must not be used.
	bool blend_init(const Compose &c, SDKSubpicBlend &blend,
	                uint32_t target_w, uint32_t target_h);
	// The picture went out: applies the latches, counts the shown unit and
	// notes the capture.
	void commit(const Compose &c);
	// What the output drew (shown_* flags), for status page 7.
	void shown(const Compose &c, uint32_t flags, uint64_t layer_us);

	// Status page 7, all zero before CONFIG.
	void status(bool raw_known, uint32_t &flags, uint64_t value[4]) const;

	// For the tests.
	uint32_t units_queued() const { return n_units_; }

private:
	struct Partial {
		bool active = false;
		uint8_t format = 0;
		bool replace = false;
		uint8_t start_kind = 0;
		uint64_t start = 0;
		uint32_t xy = 0, wh = 0;
		uint32_t total = 0, received = 0;
		std::vector<uint8_t> bytes;
	};
	void partial_drop();
	void unit_drop(unsigned i);
	void units_drop_all();
	void map_ensure();
	void held_release();
	void held_ensure(uint32_t w, uint32_t h);
	int unit_victim() const;
	uint16_t unit_complete();
	uint16_t unit_first(const uint32_t arg[10], const uint8_t *data);
	uint16_t unit_next(const uint32_t arg[10], const uint8_t *data);
	Compose resolve(bool refresh, bool known, uint64_t pts, uint32_t w,
	                uint32_t h, bool can_draw);
	void select(bool known, uint64_t pts, SDKSubpicSelection &sel) const;
	const SDKSubpicSurface *surface(const Compose &c);
	void set_clock(bool known, uint64_t pts);

	bool configured_ = false;
	bool forced_only_ = false;
	bool hold_last_ = false;
	bool filter_ = false;
	bool map_nomem_ = false, held_nomem_ = false;
	bool clock_known_ = false;
	uint64_t clock_pts_ = 0;
	uint16_t raster_w_ = 0, raster_h_ = 0;
	uint32_t received_ = 0, dropped_ = 0, shown_count_ = 0;
	std::vector<uint8_t> map_;
	std::vector<uint8_t> held_;
	uint16_t held_w_ = 0, held_h_ = 0;
	bool held_valid_ = false, held_known_ = false;
	uint64_t held_pts_ = 0;
	// The unit queue: the engine reads the descriptions as one array.
	unsigned n_units_ = 0;
	SDKSubpicUnit units_[SDK_SUBPIC_MAX_UNITS]{};
	std::vector<uint8_t> unit_bytes_[SDK_SUBPIC_MAX_UNITS];
	bool unit_shown_[SDK_SUBPIC_MAX_UNITS]{};
	Partial partial_;
	SDKSubpicClutTimeline clut_{};
	SDKSubpicHighlightTimeline highlight_{};
	// The last drawn picture, for status page 7.
	uint32_t shown_flags_ = 0;
	uint64_t shown_pts_ = pts_all_ones;
	uint32_t shown_us_ = 0;
	// Decoded display state, kept across pictures (unit serials never
	// repeat within an engine).
	struct {
		bool valid = false;
		uint32_t serial = 0, state = 0;
		SDKSubpicSurface surface{};
		SDKSubpicColor palette[256]{};
	} cache_;
	uint32_t serials_ = 0;
};

} // namespace subpicture
} // namespace zz9000_sdk

#endif
