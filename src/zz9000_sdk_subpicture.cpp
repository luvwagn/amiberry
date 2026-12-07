/*
 * Subpicture layer of a ZZ9000 media session; see zz9000_sdk_subpicture.h.
 * This follows the firmware's sdk_media_layer.c (pull request #360) command
 * by command. What differs is only what the card needs for its two cores:
 * blocks are vectors instead of card-pool pages, and nothing is pinned or
 * deferred because every picture is drawn before the command answers.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "zz9000_sdk_subpicture.h"
#include "zz9000_sdk_internal.h"

#include <cstring>
#include <new>

namespace zz9000_sdk {
namespace subpicture {

namespace {

bool words_zero(const uint32_t arg[10], unsigned first)
{
	for (unsigned i = first; i < 10; ++i) {
		if (arg[i])
			return false;
	}
	return true;
}

// The decoded-map block: the 2-bit map of the largest DVD area, then one
// extent per row for the larger of 576 rows and the raster height.
constexpr uint32_t map_bytes_max =
	((SDK_SUBPIC_DVD_MAX_WIDTH + 3) / 4) * SDK_SUBPIC_DVD_MAX_HEIGHT;

uint32_t map_block_bytes(uint32_t raster_h)
{
	const uint32_t rows = raster_h > SDK_SUBPIC_DVD_MAX_HEIGHT ?
		raster_h : SDK_SUBPIC_DVD_MAX_HEIGHT;
	return map_bytes_max + rows * static_cast<uint32_t>(sizeof(SDKSubpicExtent));
}

uint32_t held_bytes(uint32_t w, uint32_t h)
{
	const uint32_t cw = (w + 1) / 2, ch = (h + 1) / 2;
	return w * h + 2 * cw * ch;
}

// Resizes `v`, reporting a refused allocation as the card pool would.
bool allocate(std::vector<uint8_t> &v, uint32_t bytes)
{
	if (bytes > block_limit)
		return false;
	try {
		v.assign(bytes, 0);
	} catch (const std::bad_alloc &) {
		v.clear();
		v.shrink_to_fit();
		return false;
	}
	return true;
}

void release(std::vector<uint8_t> &v)
{
	v.clear();
	v.shrink_to_fit();
}

} // namespace

void Layer::reset()
{
	configured_ = forced_only_ = hold_last_ = filter_ = false;
	map_nomem_ = held_nomem_ = false;
	clock_known_ = false;
	clock_pts_ = 0;
	raster_w_ = raster_h_ = 0;
	received_ = dropped_ = shown_count_ = 0;
	release(map_);
	held_release();
	for (unsigned i = 0; i < SDK_SUBPIC_MAX_UNITS; ++i) {
		units_[i] = SDKSubpicUnit{};
		release(unit_bytes_[i]);
		unit_shown_[i] = false;
	}
	n_units_ = 0;
	partial_ = Partial{};
	clut_ = SDKSubpicClutTimeline{};
	highlight_ = SDKSubpicHighlightTimeline{};
	shown_flags_ = 0;
	shown_pts_ = pts_all_ones;
	shown_us_ = 0;
	cache_.valid = false;
	// serials_ carries on: the decode cache is keyed on it.
}

// ---- units ----------------------------------------------------------------

void Layer::partial_drop()
{
	partial_ = Partial{};
}

void Layer::drop_partial()
{
	partial_drop();
}

// Units containing CHG_COLCON were counted as dropped when they arrived.
void Layer::unit_drop(unsigned i)
{
	if (!(units_[i].flags & SDK_SUBPIC_UNIT_COLCON) && !unit_shown_[i])
		dropped_++;
	for (unsigned j = i; j + 1 < n_units_; ++j) {
		units_[j] = units_[j + 1];
		unit_bytes_[j].swap(unit_bytes_[j + 1]);
		unit_shown_[j] = unit_shown_[j + 1];
	}
	n_units_--;
	units_[n_units_] = SDKSubpicUnit{};
	release(unit_bytes_[n_units_]);
	unit_shown_[n_units_] = false;
}

void Layer::units_drop_all()
{
	while (n_units_)
		unit_drop(0);
}

// A failed allocation leaves the layer without its map: pictures go out
// without the layer and page 7 says NOMEM. Tried again whenever a command
// could make room.
void Layer::map_ensure()
{
	const uint32_t need = map_block_bytes(raster_h_);
	if (map_.size() == need) {
		map_nomem_ = false;
		return;
	}
	cache_.valid = false;
	map_nomem_ = !allocate(map_, need);
}

int Layer::unit_victim() const
{
	return sdk_subpic_unit_victim(units_, n_units_, clock_known_, clock_pts_);
}

// The last byte of the partial unit has arrived: parse it and queue it. On
// failure the old queue is untouched.
uint16_t Layer::unit_complete()
{
	Partial &p = partial_;
	SDKSubpicUnit unit;
	const int result = p.format == SDK_SUBPIC_FORMAT_DVD_SPU ?
		sdk_subpic_parse_dvd(p.bytes.data(), p.total, raster_w_, raster_h_, &unit) :
		sdk_subpic_describe_index8(p.xy, p.wh, p.total, raster_w_, raster_h_, &unit);
	if (result != SDK_SUBPIC_OK) {
		partial_drop();
		return bad_request;
	}
	if (p.replace) {
		units_drop_all();
	} else if (n_units_ == SDK_SUBPIC_MAX_UNITS) {
		// Playback can change which unit is reclaimable while a fragmented
		// unit is being received.
		const int victim = unit_victim();
		if (victim < 0) {
			partial_drop();
			return busy;
		}
		unit_drop(static_cast<unsigned>(victim));
	}
	unit.serial = ++serials_;
	if (!unit.serial)
		unit.serial = ++serials_;
	unit.start_kind = p.start_kind;
	unit.start = p.start;
	units_[n_units_] = unit;
	unit_bytes_[n_units_].swap(p.bytes);
	unit_shown_[n_units_] = false;
	n_units_++;
	received_++;
	if (unit.flags & SDK_SUBPIC_UNIT_COLCON)
		dropped_++;
	partial_drop();
	return ok;
}

// Offset 0: validates the description and checks queue space before
// allocating the block. The partial unit never evicts a complete unit.
uint16_t Layer::unit_first(const uint32_t arg[10], const uint8_t *data)
{
	Partial p;
	SDKSubpicUnit probe;
	const uint32_t length = arg[2];
	const uint32_t format = arg[3];
	uint8_t kind;
	uint64_t pts;

	if ((arg[9] & ~unit_replace) || !length || length > fragment_max ||
	    sdk_subpic_pts_from_words(arg[4], arg[5], &kind, &pts) != SDK_SUBPIC_OK)
		return bad_request;
	p.format = static_cast<uint8_t>(format);
	p.replace = (arg[9] & unit_replace) != 0;
	p.start_kind = kind;
	p.start = pts;
	if (format == format_dvd_spu) {
		// The unit's size is its first word.
		if (arg[6] || arg[7] || length < 2)
			return bad_request;
		p.total = (static_cast<uint32_t>(data[0]) << 8) | data[1];
		if (p.total < 6)
			return bad_request;
	} else if (format == format_index8) {
		const uint32_t w = arg[7] >> 16, h = arg[7] & 0xffff;
		p.xy = arg[6];
		p.wh = arg[7];
		// At most 0xffff * 0xffff + 1024, which fits 32 bits.
		p.total = w * h + SDK_SUBPIC_INDEX8_PALETTE_BYTES;
		if (sdk_subpic_describe_index8(p.xy, p.wh, p.total, raster_w_,
		                               raster_h_, &probe) != SDK_SUBPIC_OK)
			return bad_request;
	} else {
		return bad_request;
	}
	if (length > p.total)
		return bad_request;
	if (!p.replace && n_units_ == SDK_SUBPIC_MAX_UNITS && unit_victim() < 0)
		return busy;
	map_ensure();
	if (!allocate(p.bytes, p.total))
		return no_memory;
	std::memcpy(p.bytes.data(), data, length);
	p.received = length;
	p.active = true;
	partial_ = std::move(p);
	if (partial_.received == partial_.total)
		return unit_complete();
	return ok;
}

// Offset above 0: the next piece of the partial unit.
uint16_t Layer::unit_next(const uint32_t arg[10], const uint8_t *data)
{
	Partial &p = partial_;
	const uint32_t length = arg[2];
	if (!p.active || arg[8] != p.received || !length || length > fragment_max ||
	    length > p.total - p.received) {
		partial_drop();
		return bad_request;
	}
	std::memcpy(p.bytes.data() + p.received, data, length);
	p.received += length;
	if (p.received == p.total)
		return unit_complete();
	return ok;
}

uint16_t Layer::unit(const uint32_t arg[10], const uint8_t *data)
{
	if (!configured_)
		return bad_request;
	if (arg[8])
		return unit_next(arg, data);
	// A unit that starts over abandons the one being received.
	partial_drop();
	return unit_first(arg, data);
}

// ---- the other commands ---------------------------------------------------

void Layer::held_release()
{
	release(held_);
	held_w_ = held_h_ = 0;
	held_valid_ = held_known_ = false;
	held_pts_ = 0;
}

uint16_t Layer::config(const uint32_t arg[10], uint32_t coded_w, uint32_t coded_h)
{
	const uint32_t source = arg[0];
	const uint32_t flags = arg[2];
	uint32_t raster_w = arg[3] >> 16;
	uint32_t raster_h = arg[3] & 0xffff;

	if (!words_zero(arg, 4) || source > source_host ||
	    (flags & ~(flag_forced_only | flag_hold_last | flag_filter)) ||
	    (raster_w == 0) != (raster_h == 0))
		return bad_request;
	if (source == source_stream)
		return unsupported;
	if (source == source_off) {
		// The content and the memory of the layer go.
		const uint32_t serials = serials_;
		reset();
		serials_ = serials;
		return ok;
	}
	if (!raster_w) {
		raster_w = coded_w;
		raster_h = coded_h;
	}
	if (!raster_w || !raster_h || raster_w > 0xffff || raster_h > 0xffff)
		return bad_request;
	// Units are checked against the raster when they arrive, so a different
	// raster invalidates the ones held.
	if (configured_ && (raster_w_ != raster_w || raster_h_ != raster_h)) {
		partial_drop();
		units_drop_all();
	}
	configured_ = true;
	forced_only_ = (flags & flag_forced_only) != 0;
	hold_last_ = (flags & flag_hold_last) != 0;
	filter_ = (flags & flag_filter) != 0;
	if (!hold_last_ && !held_.empty())
		held_release();
	raster_w_ = static_cast<uint16_t>(raster_w);
	raster_h_ = static_cast<uint16_t>(raster_h);
	map_ensure();
	return ok;
}

uint16_t Layer::clut(const uint32_t arg[10], const uint8_t *data)
{
	SDKSubpicColor colors[16];
	uint8_t kind;
	uint64_t pts;
	if (!words_zero(arg, 4) || (arg[1] & 3) ||
	    sdk_subpic_pts_from_words(arg[2], arg[3], &kind, &pts) != SDK_SUBPIC_OK)
		return bad_request;
	if (!configured_)
		return bad_request;
	sdk_subpic_clut_from_bytes(data, colors);
	if (sdk_subpic_clut_add(&clut_, colors, kind, pts) != SDK_SUBPIC_OK)
		return busy;
	return ok;
}

uint16_t Layer::highlight(const uint32_t arg[10])
{
	if (!words_zero(arg, 8) || (arg[7] & ~highlight_off))
		return bad_request;
	if (!configured_)
		return bad_request;
	if (arg[7] & highlight_off) {
		sdk_subpic_highlight_clear(&highlight_);
		return ok;
	}
	uint8_t start_kind, end_kind;
	uint64_t start, end;
	if (sdk_subpic_pts_from_words(arg[3], arg[4], &start_kind, &start) != SDK_SUBPIC_OK ||
	    sdk_subpic_pts_from_words(arg[5], arg[6], &end_kind, &end) != SDK_SUBPIC_OK)
		return bad_request;
	SDKSubpicHighlight h;
	h.x0 = static_cast<uint16_t>(arg[0] >> 16);
	h.x1 = static_cast<uint16_t>(arg[0] & 0xffff);
	h.y0 = static_cast<uint16_t>(arg[1] >> 16);
	h.y1 = static_cast<uint16_t>(arg[1] & 0xffff);
	h.colcon = arg[2];
	const int result = sdk_subpic_highlight_add(&highlight_, &h, start_kind, start,
		end_kind == SDK_SUBPIC_START_NEXT ? SDK_SUBPIC_END_NEVER : SDK_SUBPIC_END_TIMED,
		end);
	if (result == SDK_SUBPIC_BAD)
		return bad_request;
	if (result != SDK_SUBPIC_OK)
		return busy;
	return ok;
}

uint16_t Layer::clear(const uint32_t arg[10])
{
	if (!words_zero(arg, 0))
		return bad_request;
	if (!configured_)
		return bad_request;
	partial_drop();
	units_drop_all();
	sdk_subpic_clut_drop_pending(&clut_);
	sdk_subpic_highlight_clear(&highlight_);
	return ok;
}

// ---- clock and status -----------------------------------------------------

void Layer::set_clock(bool known, uint64_t pts)
{
	clock_known_ = known;
	clock_pts_ = known ? pts & SDK_SUBPIC_PTS_MASK : 0;
}

void Layer::status(bool raw_known, uint32_t &flags, uint64_t value[4]) const
{
	flags = 0;
	for (unsigned i = 0; i < 4; ++i)
		value[i] = 0;
	if (!configured_)
		return;
	flags = status_configured |
		(map_nomem_ || held_nomem_ ? status_nomem : 0) |
		(held_valid_ ? status_held_copy : 0);
	// What the output drew last, not the reply's prediction.
	if (shown_flags_ & (shown_unit | shown_highlight))
		flags |= status_showing;
	if (shown_flags_ & shown_highlight)
		flags |= status_highlight;
	if (shown_flags_ & shown_not_drawn)
		flags |= status_not_drawn;
	if (!raw_known)
		flags |= status_pts_unknown;
	value[0] = (static_cast<uint64_t>(received_) << 32) | shown_count_;
	value[1] = shown_pts_;
	value[2] = (static_cast<uint64_t>(shown_us_) << 32) | dropped_;
	value[3] = supported;
}

// ---- per picture ----------------------------------------------------------

void Layer::held_ensure(uint32_t w, uint32_t h)
{
	if (!held_.empty() && held_w_ == w && held_h_ == h) {
		held_nomem_ = false;
		return;
	}
	held_release();
	const uint32_t need = held_bytes(w, h);
	if (!need)
		return;
	held_nomem_ = !allocate(held_, need);
	if (!held_nomem_) {
		held_w_ = static_cast<uint16_t>(w);
		held_h_ = static_cast<uint16_t>(h);
	}
}

void Layer::select(bool known, uint64_t pts, SDKSubpicSelection &sel) const
{
	sdk_subpic_select(units_, n_units_, &clut_, &highlight_, known, pts,
		forced_only_, &sel);
}

// Resolves what one picture shows: no latch is consumed and nothing is
// freed. A missing map (NOMEM) leaves the unit and highlight out, so the
// picture goes out without the layer.
Compose Layer::resolve(bool refresh, bool known, uint64_t pts, uint32_t w,
                       uint32_t h, bool can_draw)
{
	Compose c;
	c.valid = true;
	c.refresh = refresh;
	c.filter = filter_;
	select(known, pts, c.sel);
	std::memcpy(c.clut, c.sel.clut, sizeof(c.clut));
	if (map_.empty())
		map_ensure();
	if (!map_.empty()) {
		const SDKSubpicUnit *u = c.sel.has_unit ? &units_[c.sel.unit] : nullptr;
		if (u) {
			c.unit = true;
			c.unit_start_known = c.sel.unit_start_known != 0;
			c.unit_serial = u->serial;
			c.state_index = c.sel.state;
			c.state = u->states[c.sel.state];
			c.format = u->format;
			c.unit_start = c.sel.unit_start;
		}
		// A highlight recolours the pixels of a DVD unit: without one it has
		// nothing to draw, and INDEX8 units ignore it.
		if (c.sel.has_highlight && u && u->format == SDK_SUBPIC_FORMAT_DVD_SPU) {
			c.highlight = true;
			c.hl = c.sel.highlight;
		}
	}
	if (!refresh) {
		if (hold_last_) {
			held_ensure(w, h);
			c.capture = !held_.empty();
		}
	} else if (!held_.empty() && held_valid_) {
		c.held_source = true;
	}
	c.shown = can_draw && c.unit;
	return c;
}

Compose Layer::resolve_present(bool known, uint64_t pts, uint32_t w, uint32_t h,
                               bool can_draw)
{
	if (!configured_)
		return Compose{};
	return resolve(false, known, pts, w, h, can_draw);
}

Compose Layer::resolve_refresh(bool can_draw)
{
	if (!configured_)
		return Compose{};
	return resolve(true, held_known_, held_pts_, 0, 0, can_draw);
}

bool Layer::refresh_ready() const
{
	return configured_ && hold_last_ && held_valid_ && !held_.empty();
}

static uint8_t *plane_copy(uint8_t *dst, const uint8_t *src, uint32_t pitch,
                           uint32_t width, uint32_t rows)
{
	for (uint32_t y = 0; y < rows; ++y)
		std::memcpy(dst + static_cast<size_t>(y) * width,
			src + static_cast<size_t>(y) * pitch, width);
	return dst + static_cast<size_t>(width) * rows;
}

bool Layer::capture(const Compose &c, const Planes &picture)
{
	const uint32_t w = picture.width, h = picture.height;
	const uint32_t cw = (w + 1) / 2, ch = (h + 1) / 2;
	if (!c.capture || held_.empty() || w != held_w_ || h != held_h_ ||
	    held_bytes(w, h) > held_.size() || picture.y_pitch < w ||
	    picture.chroma_pitch < cw)
		return false;
	uint8_t *dst = held_.data();
	dst = plane_copy(dst, picture.y, picture.y_pitch, w, h);
	dst = plane_copy(dst, picture.cb, picture.chroma_pitch, cw, ch);
	plane_copy(dst, picture.cr, picture.chroma_pitch, cw, ch);
	return true;
}

bool Layer::held_planes(Planes &out) const
{
	const uint32_t w = held_w_, h = held_h_;
	const uint32_t cw = (w + 1) / 2, ch = (h + 1) / 2;
	if (held_.empty() || !w || !h || held_bytes(w, h) > held_.size())
		return false;
	out.width = w;
	out.height = h;
	out.y_pitch = w;
	out.chroma_pitch = cw;
	out.y = held_.data();
	out.cb = out.y + static_cast<size_t>(w) * h;
	out.cr = out.cb + static_cast<size_t>(cw) * ch;
	return true;
}

// The decoded view of the display state a picture selects, kept across
// pictures.
const SDKSubpicSurface *Layer::surface(const Compose &c)
{
	const SDKSubpicState &st = c.state;
	const bool index8 = c.format == SDK_SUBPIC_FORMAT_INDEX8;
	unsigned slot = SDK_SUBPIC_MAX_UNITS;
	for (unsigned i = 0; i < n_units_; ++i) {
		if (units_[i].serial == c.unit_serial)
			slot = i;
	}
	if (slot == SDK_SUBPIC_MAX_UNITS || map_.empty())
		return nullptr;
	const std::vector<uint8_t> &unit = unit_bytes_[slot];
	const uint32_t length = units_[slot].length;
	const uint32_t rows_bytes = static_cast<uint32_t>(st.h) * sizeof(SDKSubpicExtent);
	if (!length || length > unit.size() || map_.size() < map_bytes_max + rows_bytes ||
	    (index8 && length < SDK_SUBPIC_INDEX8_PALETTE_BYTES))
		return nullptr;
	if (cache_.valid && cache_.serial == c.unit_serial && cache_.state == c.state_index)
		return &cache_.surface;
	if (!index8 && sdk_subpic_map_bytes(st.w, st.h) > map_bytes_max)
		return nullptr;
	auto *rows = reinterpret_cast<SDKSubpicExtent *>(map_.data() + map_bytes_max);
	if (index8) {
		sdk_subpic_index8_palette(unit.data() + length - SDK_SUBPIC_INDEX8_PALETTE_BYTES,
			cache_.palette);
		sdk_subpic_index8_surface(&st, unit.data(), cache_.palette, rows,
			&cache_.surface);
	} else {
		sdk_subpic_decode(unit.data(), length, &st, map_.data(), rows,
			&cache_.surface);
	}
	cache_.serial = c.unit_serial;
	cache_.state = c.state_index;
	cache_.valid = true;
	return &cache_.surface;
}

bool Layer::blend_init(const Compose &c, SDKSubpicBlend &blend,
                       uint32_t target_w, uint32_t target_h)
{
	if (!c.valid || !c.unit)
		return false;
	const SDKSubpicSurface *s = surface(c);
	if (!s)
		return false;
	sdk_subpic_blend_init(&blend, s, &c.state, c.clut,
		c.highlight ? &c.hl : nullptr, raster_w_, raster_h_, target_w, target_h);
	blend.filter = c.filter ? 1 : 0;
	return true;
}

void Layer::commit(const Compose &c)
{
	if (!c.valid)
		return;
	sdk_subpic_update(units_, n_units_, &clut_, &highlight_, &c.sel);
	set_clock(c.sel.clock_known != 0, c.sel.pts);
	if (c.capture) {
		held_valid_ = true;
		held_known_ = c.sel.clock_known != 0;
		held_pts_ = c.sel.pts;
	}
	if (c.shown && c.unit) {
		for (unsigned i = 0; i < n_units_; ++i) {
			if (units_[i].serial == c.sel.unit_serial && !unit_shown_[i]) {
				unit_shown_[i] = true;
				shown_count_++;
			}
		}
	}
}

void Layer::shown(const Compose &c, uint32_t flags, uint64_t layer_us)
{
	if (!c.valid)
		return;
	shown_flags_ = flags;
	shown_pts_ = (flags & shown_unit) && c.unit_start_known ? c.unit_start : pts_all_ones;
	shown_us_ = static_cast<uint32_t>(layer_us > UINT32_MAX ? UINT32_MAX : layer_us);
}

} // namespace subpicture
} // namespace zz9000_sdk
