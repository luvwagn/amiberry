// Subpicture layer of the emulated ZZ9000 media session: SUBPICTURE
// (0x0b0f), REFRESH (0x0b10), DECODE's PTS_JUMP flag and status page 7, as
// the firmware's pull request #360 specifies them
// (sdk/docs/zz9k-media-subpicture.md).
//
// Usage: zz9000_sdk_subpicture_test MPEG1_PS MPEG2_PS MPEG2_PS_WITH_JUMP MPEG2_PS_LOOPED
#include "zz9000_sdk.h"
#include "zz9000_sdk_test_mailbox.h"
#include "zz9000_sdk_media_output.h"
#include "zz9000_sdk_subpicture.h"

#include <array>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <thread>
#include <vector>

namespace {
using zz9000_sdk::Engine;
namespace sp = zz9000_sdk::subpicture;
namespace mo = zz9000_sdk::media_output;

uint16_t get16(const uint8_t *p) { return (p[0] << 8) | p[1]; }
uint32_t get32(const uint8_t *p) { return (get16(p) << 16) | get16(p + 2); }
uint64_t get64(const uint8_t *p)
{
	return (static_cast<uint64_t>(get32(p)) << 32) | get32(p + 4);
}
void put16(uint8_t *p, uint16_t n) { p[0] = n >> 8; p[1] = n; }
void put32(uint8_t *p, uint32_t n) { put16(p, n >> 16); put16(p + 2, n); }

constexpr uint16_t st_ok = 0, st_busy = 2, st_unsupported = 3, st_bad_request = 4,
	st_bad_handle = 5;
constexpr uint32_t flag_backpressure = 1u << 8, flag_presented = 1u << 9,
	flag_output_pending = 1u << 16;
constexpr uint64_t mask33 = 0x1ffffffffull;
constexpr uint32_t overlay_offset = 0x03310000;

std::vector<uint8_t> read_all(const char *path)
{
	std::ifstream file(path, std::ios::binary);
	std::vector<uint8_t> data{std::istreambuf_iterator<char>{file}, {}};
	assert(!data.empty());
	return data;
}

struct Mailbox {
	std::vector<uint8_t> board;
	Engine sdk;
	uint8_t *mb;
	uint32_t entries;
	uint32_t request_id = 0, completion_head = 0;
	uint16_t last_status = 0;

	Mailbox()
		: board(128 * 1024 * 1024), sdk(board.data(), board.size()),
		  mb(zz9000_test_mailbox(sdk, board.data())), entries(get32(mb + 16)) {}

	const uint8_t *call(uint16_t opcode, const uint8_t *payload, uint16_t length,
	                    uint16_t status = 0) {
		const uint32_t tail = get32(mb + 24);
		auto *request = mb + get32(mb + 12) + tail * 64;
		std::fill(request, request + 64, 0);
		put32(request, ++request_id);
		put16(request + 4, opcode);
		put16(request + 10, length);
		if (payload)
			std::copy(payload, payload + length, request + 16);
		put32(mb + 24, (tail + 1) % entries);
		sdk.poll();
		const auto *reply = mb + get32(mb + 28) + completion_head * 64;
		assert(get32(reply) == request_id);
		last_status = get16(reply + 6);
		if (status != 0xffff && last_status != status) {
			std::fprintf(stderr, "opcode %04x: status %u, expected %u\n", opcode,
				last_status, status);
			assert(false);
		}
		completion_head = (completion_head + 1) % entries;
		put32(mb + 36, completion_head);
		return reply + 16;
	}

	uint32_t allocate(uint32_t length) {
		uint8_t request[48] = {};
		put32(request, length);
		put32(request + 4, 16);
		put32(request + 8, 1);
		return get32(call(0x0100, request, 12));
	}
};

// ---- building subpicture units ---------------------------------------------

// A run-length row: (count, pixel value) pairs; a count of 0 fills the rest.
using Row = std::vector<std::pair<uint32_t, uint8_t>>;

struct Nibbles {
	std::vector<uint8_t> bytes;
	bool half = false;
	void put(uint8_t n) {
		if (!half)
			bytes.push_back(static_cast<uint8_t>(n << 4));
		else
			bytes.back() |= n & 15;
		half = !half;
	}
	void align() { half = false; }
};

// DVD RLE: 4, 8, 12 or 16 bits per run, rows byte aligned.
void encode_row(Nibbles &out, const Row &row)
{
	for (const auto &[count, value] : row) {
		const uint32_t code = (count << 2) | value;
		if (count == 0) {
			out.put(0); out.put(0); out.put(0); out.put(value & 3);
		} else if (count < 4) {
			out.put(static_cast<uint8_t>(code));
		} else if (count < 16) {
			out.put(static_cast<uint8_t>(code >> 4)); out.put(static_cast<uint8_t>(code));
		} else if (count < 64) {
			out.put(0); out.put(static_cast<uint8_t>(code >> 4));
			out.put(static_cast<uint8_t>(code));
		} else {
			assert(count < 256);
			out.put(0); out.put(static_cast<uint8_t>(code >> 8));
			out.put(static_cast<uint8_t>(code >> 4)); out.put(static_cast<uint8_t>(code));
		}
	}
	out.align();
}

struct Spu {
	uint16_t x = 0, y = 0, w = 0, h = 0;
	std::vector<Row> rows;         // h rows
	uint16_t colors = 0x3210;      // SET_COLOR nibbles, value 0 in bits 3..0
	uint16_t contrast = 0xfff0;    // SET_CONTR nibbles
	bool forced = false;
	int stop_delay = -1;           // STP_DSP after this many delay units
};

// A whole DVD SPU unit: header, top field, bottom field, control sequences.
std::vector<uint8_t> build_spu(const Spu &s)
{
	Nibbles top, bottom;
	for (uint32_t r = 0; r < s.h; r += 2)
		encode_row(top, s.rows[r]);
	for (uint32_t r = 1; r < s.h; r += 2)
		encode_row(bottom, s.rows[r]);
	std::vector<uint8_t> unit(4);
	const uint16_t top_offset = 4;
	unit.insert(unit.end(), top.bytes.begin(), top.bytes.end());
	const uint16_t bottom_offset = static_cast<uint16_t>(unit.size());
	unit.insert(unit.end(), bottom.bytes.begin(), bottom.bytes.end());
	const uint16_t dcsq = static_cast<uint16_t>(unit.size());
	std::vector<uint8_t> first = {0, 0, 0, 0};
	first.push_back(s.forced ? 0x00 : 0x01);
	first.push_back(0x03); first.push_back(s.colors >> 8); first.push_back(s.colors & 0xff);
	first.push_back(0x04); first.push_back(s.contrast >> 8); first.push_back(s.contrast & 0xff);
	const uint32_t x2 = s.x + s.w - 1, y2 = s.y + s.h - 1;
	first.push_back(0x05);
	first.push_back(static_cast<uint8_t>(s.x >> 4));
	first.push_back(static_cast<uint8_t>(((s.x & 15) << 4) | (x2 >> 8)));
	first.push_back(static_cast<uint8_t>(x2 & 0xff));
	first.push_back(static_cast<uint8_t>(s.y >> 4));
	first.push_back(static_cast<uint8_t>(((s.y & 15) << 4) | (y2 >> 8)));
	first.push_back(static_cast<uint8_t>(y2 & 0xff));
	first.push_back(0x06);
	first.push_back(top_offset >> 8); first.push_back(top_offset & 0xff);
	first.push_back(bottom_offset >> 8); first.push_back(bottom_offset & 0xff);
	first.push_back(0xff);
	const uint16_t second = static_cast<uint16_t>(dcsq + first.size());
	const uint16_t last = s.stop_delay >= 0 ? second : dcsq;
	put16(first.data() + 2, last);
	unit.insert(unit.end(), first.begin(), first.end());
	if (s.stop_delay >= 0) {
		std::vector<uint8_t> stop = {0, 0, 0, 0, 0x02, 0xff};
		put16(stop.data(), static_cast<uint16_t>(s.stop_delay));
		put16(stop.data() + 2, second);
		unit.insert(unit.end(), stop.begin(), stop.end());
	}
	put16(unit.data(), static_cast<uint16_t>(unit.size()));
	put16(unit.data() + 2, dcsq);
	return unit;
}

// A w x h area of one pixel value.
Spu solid(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint8_t value)
{
	Spu s;
	s.x = x; s.y = y; s.w = w; s.h = h;
	s.rows.assign(h, Row{{0, value}});
	return s;
}

// CLUT entries, 0x00YYCrCb.
constexpr uint32_t white = 0x00eb8080, red = 0x0051f05a, blue = 0x00296ef0;

std::array<uint32_t, 16> clut_words()
{
	std::array<uint32_t, 16> words{};
	for (unsigned i = 0; i < 16; ++i)
		words[i] = 0x00108080;
	words[1] = white;
	words[2] = red;
	words[3] = blue;
	return words;
}

uint8_t clut_y(uint32_t w) { return static_cast<uint8_t>(w >> 16); }
uint8_t clut_cr(uint32_t w) { return static_cast<uint8_t>(w >> 8); }
uint8_t clut_cb(uint32_t w) { return static_cast<uint8_t>(w); }

using Args = std::array<uint32_t, 10>;

uint32_t pts_hi(uint64_t pts) { return pts == UINT64_MAX ? 0xffffffffu : static_cast<uint32_t>(pts >> 32); }
uint32_t pts_lo(uint64_t pts) { return static_cast<uint32_t>(pts); }

// ---- a media session ---------------------------------------------------------

struct Status7 {
	uint32_t flags;
	uint64_t v[4];
};

struct Session {
	Mailbox mailbox;
	std::vector<uint8_t> input;
	uint32_t width, height;
	uint32_t staging = 0, data = 0, session = 0, out_buffer = 0;
	bool shared = false;
	mo::Config config;
	mo::Layout layout;
	size_t offset = 0;
	uint8_t request[48] = {};
	// From the last DECODE that held a picture.
	uint32_t decode_flags = 0;
	uint64_t video_pts = UINT64_MAX;
	uint32_t data_used = 0;

	Session(const std::vector<uint8_t> &in, uint32_t video_codec, uint32_t w, uint32_t h,
	        const mo::Config *shared_config = nullptr)
		: input(in), width(w), height(h) {
		staging = mailbox.allocate(65536);
		data = mailbox.allocate(256 * 1024);
		shared = shared_config != nullptr;
		if (shared) {
			config = *shared_config;
			assert(mo::check(config, layout) == 0);
			out_buffer = mailbox.allocate(config.buffer_offset + layout.span_bytes + 64);
		} else {
			Engine::OverlayGeometry geometry;
			geometry.dst_w = w; geometry.dst_h = h;
			geometry.screen_w = w; geometry.screen_h = h;
			mailbox.sdk.set_overlay(overlay_offset, w, h, w * 2, 0, true, true, geometry);
		}
		clear();
		put32(request, video_codec); put32(request + 4, 1);
		put32(request + 8, w); put32(request + 12, h);
		put32(request + 16, shared ? 2 : 1);
		session = get32(mailbox.call(0x0b04, request, 44));
		assert(session);
		if (shared) {
			clear();
			put32(request, session); put32(request + 4, out_buffer);
			put32(request + 8, config.buffer_offset); put32(request + 12, config.slot_stride);
			put32(request + 16, config.width); put32(request + 20, config.height);
			put32(request + 24, config.format); put32(request + 28, config.pitch);
			put32(request + 32, config.flags);
			mailbox.call(0x0b0e, request, 48);
		}
	}

	~Session() {
		clear();
		put32(request, session);
		mailbox.call(0x0b0d, request, 16, 0xffff);
	}

	void clear() { std::fill(std::begin(request), std::end(request), 0); }

	// Feeds input and decodes until a picture is held. False at the end.
	bool decode() {
		for (unsigned guard = 0; guard < 30000; ++guard) {
			if (offset < input.size()) {
				const uint32_t bytes = static_cast<uint32_t>(
					std::min<size_t>(4096, input.size() - offset));
				std::copy(input.begin() + offset, input.begin() + offset + bytes,
					mailbox.sdk.buffer_data(staging));
				clear();
				put32(request, session); put32(request + 4, staging);
				put32(request + 12, bytes);
				put32(request + 16, offset + bytes == input.size());
				const auto *reply = mailbox.call(0x0b05, request, 20, 0xffff);
				if (mailbox.last_status == 0)
					offset += get32(reply + 40);
			}
			clear();
			put32(request, session);
			const auto *reply = mailbox.call(0x0b06, request, 16, 0xffff);
			if (mailbox.last_status == st_busy) {
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
				continue;
			}
			assert(mailbox.last_status == 0);
			const uint32_t state = get32(reply + 4);
			if (state == 3) {
				decode_flags = get32(reply + 44);
				video_pts = get64(reply + 28);
				return true;
			}
			if (state == 4)
				return false;
			if (state == 1 && offset == input.size())
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		assert(false);
		return false;
	}

	const uint8_t *simple(uint16_t opcode, uint16_t status = 0) {
		clear();
		put32(request, session);
		return mailbox.call(opcode, request, 16, status);
	}
	const uint8_t *present(uint16_t status = 0) { return simple(0x0b08, status); }
	const uint8_t *refresh(uint16_t status = 0) { return simple(0x0b10, status); }

	const uint8_t *sub(uint32_t command, const Args &arg, uint16_t status = 0,
	                   uint16_t length = 48, uint32_t session_id = 0) {
		clear();
		put32(request, session_id ? session_id : session);
		put32(request + 4, command);
		for (unsigned i = 0; i < 10; ++i)
			put32(request + 8 + i * 4, arg[i]);
		return mailbox.call(sp::op_subpicture, request, length, status);
	}

	// Copies bytes into the data buffer and returns their offset.
	uint32_t stage(const std::vector<uint8_t> &bytes) {
		if (data_used + bytes.size() > 256 * 1024)
			data_used = 0;
		const uint32_t at = data_used;
		std::copy(bytes.begin(), bytes.end(), mailbox.sdk.buffer_data(data) + at);
		data_used += static_cast<uint32_t>((bytes.size() + 3) & ~size_t(3));
		return at;
	}

	const uint8_t *config_layer(uint32_t flags, uint32_t raster = 0, uint16_t status = 0) {
		return sub(sp::cmd_config, {sp::source_host, 0, flags, raster}, status);
	}

	const uint8_t *clut(const std::array<uint32_t, 16> &words, uint64_t start = UINT64_MAX,
	                    uint16_t status = 0) {
		std::vector<uint8_t> bytes(64);
		for (unsigned i = 0; i < 16; ++i)
			put32(bytes.data() + i * 4, words[i]);
		return sub(sp::cmd_clut, {data, stage(bytes), pts_hi(start), pts_lo(start)}, status);
	}

	const uint8_t *unit(const std::vector<uint8_t> &bytes, uint64_t start = UINT64_MAX,
	                    uint32_t flags = 0, uint16_t status = 0) {
		return sub(sp::cmd_unit, {data, stage(bytes), static_cast<uint32_t>(bytes.size()),
			sp::format_dvd_spu, pts_hi(start), pts_lo(start), 0, 0, 0, flags}, status);
	}

	const uint8_t *highlight(uint16_t x0, uint16_t x1, uint16_t y0, uint16_t y1,
	                         uint32_t colcon, uint64_t start = UINT64_MAX,
	                         uint64_t end = UINT64_MAX, uint16_t status = 0) {
		return sub(sp::cmd_highlight, {(uint32_t(x0) << 16) | x1, (uint32_t(y0) << 16) | y1,
			colcon, pts_hi(start), pts_lo(start), pts_hi(end), pts_lo(end)}, status);
	}

	Status7 status7() {
		clear();
		put32(request, session); put32(request + 4, sp::status_page);
		const auto *reply = mailbox.call(0x0b0a, request, 16);
		assert(get32(reply) == session && get32(reply + 8) == sp::status_page);
		Status7 s;
		s.flags = get32(reply + 12);
		for (unsigned i = 0; i < 4; ++i)
			s.v[i] = get64(reply + 16 + i * 8);
		return s;
	}

	uint64_t page_value(uint32_t page, unsigned index) {
		clear();
		put32(request, session); put32(request + 4, page);
		return get64(mailbox.call(0x0b0a, request, 16) + 16 + index * 8);
	}

	std::vector<uint8_t> overlay() const {
		const auto *p = mailbox.board.data() + overlay_offset;
		return std::vector<uint8_t>(p, p + static_cast<size_t>(width) * height * 2);
	}

	std::vector<uint8_t> slot(uint32_t which) {
		const auto *p = mailbox.sdk.buffer_data(out_buffer) + config.buffer_offset +
			(which ? config.slot_stride : 0);
		return std::vector<uint8_t>(p, p + layout.picture_bytes);
	}
};

// The pictures of a run without a layer, to compare against.
std::vector<std::vector<uint8_t>> reference_frames(const std::vector<uint8_t> &input,
	uint32_t codec, uint32_t w, uint32_t h, size_t count, std::vector<uint64_t> *pts = nullptr)
{
	Session s(input, codec, w, h);
	std::vector<std::vector<uint8_t>> frames;
	while (frames.size() < count && s.decode()) {
		assert(!(s.decode_flags & sp::result_pts_jump));
		if (pts)
			pts->push_back(s.video_pts);
		s.present();
		frames.push_back(s.overlay());
	}
	return frames;
}

// The YUY2 overlay bytes with `colour` (0x00YYCrCb, opaque) over the area.
std::vector<uint8_t> paint(std::vector<uint8_t> frame, uint32_t width, uint32_t x,
                           uint32_t y, uint32_t w, uint32_t h, uint32_t colour)
{
	for (uint32_t r = y; r < y + h; ++r) {
		for (uint32_t c = x; c < x + w; ++c) {
			uint8_t *p = frame.data() + (static_cast<size_t>(r) * width + c) * 2;
			p[0] = clut_y(colour);
			p[1] = (c & 1) ? clut_cr(colour) : clut_cb(colour);
		}
	}
	return frame;
}

// ---- tests ---------------------------------------------------------------------

// Discovery, command validation, page 7 and CONFIG off. MPEG-1 (pl_mpeg),
// so it runs without FFmpeg.
void check_commands(const std::vector<uint8_t> &mpeg1)
{
	Session s(mpeg1, 1, 160, 120);
	uint8_t request[48] = {};
	put32(request, 0x0b00);
	const auto *reply = s.mailbox.call(0x0004, request, 4);
	assert(get32(reply + 20) == sp::video_opcode_count);

	// Nothing before CONFIG: page 7 is all zero, the other commands refuse.
	Status7 st = s.status7();
	assert(st.flags == 0 && !st.v[0] && !st.v[1] && !st.v[2] && !st.v[3]);
	s.clut(clut_words(), UINT64_MAX, st_bad_request);
	s.highlight(0, 1, 0, 1, 0, UINT64_MAX, UINT64_MAX, st_bad_request);
	s.unit(build_spu(solid(0, 0, 4, 2, 1)), UINT64_MAX, 0, st_bad_request);
	s.sub(sp::cmd_clear, {}, st_bad_request);
	s.refresh(st_bad_request);

	// The payload is exactly 48 bytes and names the session.
	s.sub(sp::cmd_config, {sp::source_host}, st_bad_request, 44);
	s.sub(sp::cmd_config, {sp::source_host}, st_bad_handle, 48, s.session + 1);
	// CONFIG: the stream source is known but not implemented. FILTER is
	// taken (firmware 3.0.0-rc1, PR 366).
	s.sub(sp::cmd_config, {sp::source_stream}, st_unsupported);
	s.config_layer(sp::flag_filter);
	s.sub(sp::cmd_config, {3}, st_bad_request);
	s.config_layer(8, 0, st_bad_request);
	s.config_layer(0, 160u << 16, st_bad_request);    // width without height
	s.sub(sp::cmd_config, {sp::source_host, 0, 0, 0, 1}, st_bad_request);
	reply = s.config_layer(0);
	assert(get32(reply) == s.session && !(get32(reply + 44) & flag_backpressure));
	st = s.status7();
	// pl_mpeg has no picture timestamps: the raw clock stays unknown.
	assert(st.flags == (sp::status_configured | sp::status_pts_unknown));
	assert(st.v[0] == 0 && st.v[1] == sp::pts_all_ones && st.v[2] == 0);
	assert(st.v[3] == 0x70302);   // FILTER's bit 18 too (3.0.0-rc1)
	s.sub(6, {}, st_bad_request);                     // unknown command
	s.sub(sp::cmd_clear, {1}, st_bad_request);         // CLEAR takes no words
	// CLUT: four-byte aligned, inside a buffer the client owns.
	s.sub(sp::cmd_clut, {s.data, 2, 0xffffffffu, 0xffffffffu}, st_bad_request);
	s.sub(sp::cmd_clut, {s.data + 99, 0, 0xffffffffu, 0xffffffffu}, st_bad_handle);
	s.sub(sp::cmd_clut, {s.data, 256 * 1024 - 32, 0xffffffffu, 0xffffffffu}, st_bad_request);
	s.sub(sp::cmd_clut, {s.data, 0, 2, 0}, st_bad_request);   // PTS hi above bit 0
	// UNIT: DVD units carry no INDEX8 words; unknown formats and flags.
	auto unit = build_spu(solid(8, 8, 16, 4, 1));
	s.sub(sp::cmd_unit, {s.data, s.stage(unit), static_cast<uint32_t>(unit.size()),
		sp::format_dvd_spu, 0xffffffffu, 0xffffffffu, 1, 0, 0, 0}, st_bad_request);
	s.sub(sp::cmd_unit, {s.data, s.stage(unit), static_cast<uint32_t>(unit.size()),
		3, 0xffffffffu, 0xffffffffu}, st_bad_request);
	s.unit(unit, UINT64_MAX, 2, st_bad_request);
	// A unit outside the raster does not parse.
	s.unit(build_spu(solid(150, 8, 16, 4, 1)), UINT64_MAX, 0, st_bad_request);
	// HIGHLIGHT: an inverted rectangle, unknown flags.
	s.highlight(10, 5, 0, 1, 0, UINT64_MAX, UINT64_MAX, st_bad_request);
	s.sub(sp::cmd_highlight, {0, 0, 0, 0xffffffffu, 0xffffffffu, 0xffffffffu,
		0xffffffffu, 2}, st_bad_request);
	// REFRESH needs HOLD_LAST.
	s.refresh(st_bad_request);
	assert(s.status7().v[0] == 0);

	// Backpressure: four units waiting for a time the clock has not reached
	// fill the queue; a fifth is refused with BUSY and the session state.
	for (uint64_t i = 0; i < 4; ++i)
		s.unit(unit, 900000 + i);
	reply = s.unit(unit, 900010, 0, st_busy);
	assert(get32(reply) == s.session && (get32(reply + 44) & flag_backpressure));
	assert(s.status7().v[0] == (uint64_t(4) << 32));
	// REPLACE drops the queue first: the four count as dropped.
	s.unit(unit, UINT64_MAX, sp::unit_replace);
	st = s.status7();
	assert(st.v[0] == (uint64_t(5) << 32) && (st.v[2] & 0xffffffffu) == 4);
	// Two pending CLUTs, then BUSY; a NEXT CLUT replaces the pending ones.
	s.clut(clut_words(), 900000);
	s.clut(clut_words(), 900001);
	reply = s.clut(clut_words(), 900002, st_busy);
	assert(get32(reply + 44) & flag_backpressure);
	s.clut(clut_words());
	// Four pending highlights, then BUSY.
	for (uint64_t i = 0; i < 4; ++i)
		s.highlight(0, 1, 0, 1, 0, 900000 + i);
	s.highlight(0, 1, 0, 1, 0, 900010, UINT64_MAX, st_busy);
	s.sub(sp::cmd_clear, {});

	// Fragments: offsets must follow on; a wrong one ends the unit.
	const auto big = build_spu(solid(0, 0, 160, 40, 2));
	const uint32_t at = s.stage(big);
	const uint32_t total = static_cast<uint32_t>(big.size());
	assert(total > 40);
	const auto fragment = [&](uint32_t from, uint32_t length, uint16_t status) {
		return s.sub(sp::cmd_unit, {s.data, at + from, length, sp::format_dvd_spu,
			0xffffffffu, 0xffffffffu, 0, 0, from, 0}, status);
	};
	fragment(0, 16, st_ok);
	fragment(20, 8, st_bad_request);          // not where the last one ended
	fragment(16, 8, st_bad_request);          // the unit was dropped
	fragment(0, 16, st_ok);
	fragment(16, total - 16 - 4, st_ok);
	fragment(total - 4, 8, st_bad_request);   // past the unit's size word
	fragment(0, 16, st_ok);
	fragment(16, total - 20, st_ok);
	assert(s.status7().v[0] >> 32 == 5);
	fragment(total - 4, 4, st_ok);
	assert(s.status7().v[0] >> 32 == 6);

	// CONFIG off drops the layer: page 7 is all zero again.
	s.sub(sp::cmd_config, {sp::source_off});
	st = s.status7();
	assert(st.flags == 0 && !st.v[0] && !st.v[3]);
	s.clut(clut_words(), UINT64_MAX, st_bad_request);
}

// Without a clock (pl_mpeg), NEXT items latch at the next picture with an
// unknown start: the unit, the highlight and an INDEX8 unit still show, and
// FORCED_ONLY filters unforced DVD units.
void check_untimed(const std::vector<uint8_t> &mpeg1)
{
	const auto reference = reference_frames(mpeg1, 1, 160, 120, 6);
	assert(reference.size() == 6);
	Session s(mpeg1, 1, 160, 120);
	s.config_layer(sp::flag_forced_only);
	s.clut(clut_words());
	Spu plain = solid(20, 30, 40, 10, 1);
	s.unit(build_spu(plain));
	assert(s.decode());
	auto reply = s.present();
	// Not forced: filtered out.
	assert((get32(reply + 44) & flag_presented) && !(get32(reply + 44) & sp::result_shown));
	assert(s.overlay() == reference[0]);
	Status7 st = s.status7();
	assert(!(st.flags & sp::status_showing) && st.v[1] == sp::pts_all_ones);

	Spu forced = plain;
	forced.forced = true;
	s.unit(build_spu(forced));
	assert(s.decode());
	reply = s.present();
	assert(get32(reply + 44) & sp::result_shown);
	assert(s.overlay() == paint(reference[1], 160, 20, 30, 40, 10, white));
	st = s.status7();
	assert(st.flags == (sp::status_configured | sp::status_showing | sp::status_pts_unknown));
	assert(st.v[0] == ((uint64_t(2) << 32) | 1) && st.v[1] == sp::pts_all_ones);

	// A menu button: a transparent background unit, and a highlight that
	// shows the background inside its rectangle in its own colour.
	s.config_layer(0);
	Spu menu = solid(10, 10, 100, 60, 0);
	menu.contrast = 0x0000;
	s.unit(build_spu(menu), UINT64_MAX, sp::unit_replace);
	s.highlight(30, 59, 20, 39, 0x00020000 | 0x000f);  // value 0: entry 2, contrast 15
	assert(s.decode());
	reply = s.present();
	assert(get32(reply + 44) & sp::result_shown);
	assert(s.overlay() == paint(reference[2], 160, 30, 20, 30, 20, red));
	st = s.status7();
	assert(st.flags & sp::status_highlight);
	// HIGHLIGHT OFF: the unit draws nothing visible but is still shown.
	s.sub(sp::cmd_highlight, {0, 0, 0, 0, 0, 0, 0, sp::highlight_off});
	assert(s.decode());
	s.present();
	assert(s.overlay() == reference[3]);
	assert(!(s.status7().flags & sp::status_highlight));

	// INDEX8: packed rows, then 256 ARGB words. Opaque pixels replace the
	// picture with their BT.601 colour, transparent ones leave it alone.
	const uint32_t w = 6, h = 3;
	std::vector<uint8_t> bitmap(w * h + 1024);
	for (uint32_t i = 0; i < w * h; ++i)
		bitmap[i] = i % 3 == 0 ? 0 : 7;
	put32(bitmap.data() + w * h + 7 * 4, 0xff20c040);
	s.sub(sp::cmd_unit, {s.data, s.stage(bitmap), static_cast<uint32_t>(bitmap.size()),
		sp::format_index8, 0xffffffffu, 0xffffffffu, (40u << 16) | 50, (w << 16) | h,
		0, sp::unit_replace});
	assert(s.decode());
	reply = s.present();
	assert(get32(reply + 44) & sp::result_shown);
	const SDKSubpicColor ycc = sdk_subpic_argb_to_ycc(0xff20c040);
	auto expected = reference[4];
	for (uint32_t i = 0; i < w * h; ++i) {
		const uint32_t x = 40 + i % w, y = 50 + i / w;
		uint8_t *p = expected.data() + (static_cast<size_t>(y) * 160 + x) * 2;
		if (i % 3 != 0)
			p[0] = ycc.y;
		// A YUY2 pair takes its chroma weight from the even pixel, so both
		// chroma bytes follow it.
		if ((i & ~1u) % 3 != 0)
			p[1] = (x & 1) ? ycc.cr : ycc.cb;
	}
	assert(s.overlay() == expected);
}

// Timed units against the raw PTS of an MPEG-2 Program Stream (FFmpeg).
void check_timed(const std::vector<uint8_t> &mpeg2)
{
	std::vector<uint64_t> pts;
	const auto reference = reference_frames(mpeg2, 2, 160, 120, 12, &pts);
	assert(reference.size() == 12);
	for (size_t i = 1; i < pts.size(); ++i)
		assert(pts[i] == pts[0] + i * 3600); // 25 frames a second

	Session s(mpeg2, 2, 160, 120);
	s.config_layer(0);
	s.clut(clut_words());
	// Shown from picture 3; STP_DSP 11 delay units (11264 ticks) later, so
	// pictures 3 to 6 show it.
	Spu timed = solid(20, 30, 40, 10, 1);
	timed.stop_delay = 11;
	const uint64_t start = pts[3] & mask33;
	s.unit(build_spu(timed), start);
	// A CLUT change from picture 5: the unit turns red.
	auto words = clut_words();
	words[1] = red;
	s.clut(words, pts[5] & mask33);
	for (size_t i = 0; i < 12; ++i) {
		assert(s.decode());
		assert(s.video_pts == pts[i]);
		assert(!(s.decode_flags & sp::result_pts_jump));
		const auto *reply = s.present();
		const bool on = i >= 3 && i <= 6;
		assert(((get32(reply + 44) & sp::result_shown) != 0) == on);
		const auto picture = s.overlay();
		if (!on) {
			assert(picture == reference[i]);
		} else {
			assert(picture == paint(reference[i], 160, 20, 30, 40, 10, i >= 5 ? red : white));
			const Status7 st = s.status7();
			assert(st.flags == (sp::status_configured | sp::status_showing));
			assert(st.v[1] == start);
		}
	}
	const Status7 st = s.status7();
	assert(!(st.flags & (sp::status_showing | sp::status_pts_unknown)));
	assert(st.v[0] == ((uint64_t(1) << 32) | 1) && (st.v[2] & 0xffffffffu) == 0);
	assert(st.v[1] == sp::pts_all_ones);
}

// DECODE flags a picture whose raw PTS does not follow on from the last
// one, only after CONFIG and never on the first picture.
void check_pts_jump(const std::vector<uint8_t> &jumping)
{
	for (const bool configure : {false, true}) {
		Session s(jumping, 2, 160, 120);
		if (configure)
			s.config_layer(0);
		unsigned pictures = 0, jumps = 0;
		uint64_t last = UINT64_MAX;
		while (s.decode()) {
			const bool jump = (s.decode_flags & sp::result_pts_jump) != 0;
			if (jump) {
				// Ten seconds later than the next picture would be.
				assert(last != UINT64_MAX && s.video_pts > last + 3600 * 2);
				jumps++;
			}
			assert(pictures > 0 || !jump);
			last = s.video_pts;
			s.present();
			pictures++;
		}
		assert(pictures >= 40);
		assert(jumps == (configure ? 1u : 0u));
	}
}

// HOLD_LAST keeps an unblended copy of the last presented picture; REFRESH
// shows it again with the layer as it is now, apart from PRESENT.
void check_refresh(const std::vector<uint8_t> &mpeg2)
{
	const auto reference = reference_frames(mpeg2, 2, 160, 120, 3);
	Session s(mpeg2, 2, 160, 120);
	s.config_layer(sp::flag_hold_last);
	s.refresh(st_bad_request); // nothing captured yet
	s.clut(clut_words());
	s.unit(build_spu(solid(20, 30, 40, 10, 2)));
	assert(s.decode());
	auto reply = s.present();
	assert(get32(reply + 44) & sp::result_shown);
	assert(s.overlay() == paint(reference[0], 160, 20, 30, 40, 10, red));
	assert(s.status7().flags & sp::status_held_copy);

	// A new button on the same still: the old unit is gone from the copy.
	s.sub(sp::cmd_clear, {});
	s.unit(build_spu(solid(80, 60, 30, 20, 3)));
	reply = s.refresh();
	assert((get32(reply + 44) & (flag_presented | sp::result_shown)) ==
	       (flag_presented | sp::result_shown));
	assert(s.overlay() == paint(reference[0], 160, 80, 60, 30, 20, blue));
	Status7 st = s.status7();
	assert(st.v[0] == ((uint64_t(2) << 32) | 2) && (st.v[2] & 0xffffffffu) == 0);

	// REFRESH leaves a decoded picture held for its own PRESENT, and does
	// not count as one.
	assert(s.decode());
	const uint64_t presented = s.page_value(2, 2);
	s.sub(sp::cmd_clear, {});
	reply = s.refresh();
	assert(!(get32(reply + 44) & sp::result_shown) && (get32(reply + 44) & 4)); // still HELD
	assert(s.overlay() == reference[0]);
	assert(s.page_value(2, 2) == presented);
	s.simple(0x0b06, st_busy);
	s.present();
	assert(s.overlay() == reference[1]);
	assert(s.page_value(2, 2) == presented + 1);
	// Without HOLD_LAST the copy goes and REFRESH is refused.
	s.config_layer(0);
	assert(!(s.status7().flags & sp::status_held_copy));
	s.refresh(st_bad_request);
}

// The shared-buffer output blends in YCbCr before the conversion; REFRESH
// converts the held copy into the next slot without counting as PRESENT.
void check_shared(const std::vector<uint8_t> &mpeg2)
{
	mo::Config config;
	config.width = 120; config.height = 90;
	config.format = mo::surface_rgb565;
	config.flags = mo::flag_scale_nearest;
	config.pitch = 240;
	config.buffer_offset = 8;
	mo::Layout layout;
	assert(mo::check(config, layout) == 0);
	config.slot_stride = layout.picture_bytes + 16;
	const auto reference = reference_frames(mpeg2, 2, 160, 120, 2);

	// The expected picture: the reference planes through the converter,
	// with the same unit blended at the output size.
	const Spu shape = solid(20, 30, 40, 10, 1);
	const auto unit_bytes = build_spu(shape);
	SDKSubpicUnit unit;
	assert(sdk_subpic_parse_dvd(unit_bytes.data(), static_cast<uint32_t>(unit_bytes.size()),
		160, 120, &unit) == SDK_SUBPIC_OK);
	std::vector<uint8_t> map(sdk_subpic_map_bytes(shape.w, shape.h));
	std::vector<SDKSubpicExtent> rows(shape.h);
	SDKSubpicSurface surface;
	assert(sdk_subpic_decode(unit_bytes.data(), static_cast<uint32_t>(unit_bytes.size()),
		&unit.states[0], map.data(), rows.data(), &surface) == SDK_SUBPIC_OK);
	std::vector<uint8_t> clut_bytes(64);
	const auto words = clut_words();
	for (unsigned i = 0; i < 16; ++i)
		put32(clut_bytes.data() + i * 4, words[i]);
	SDKSubpicColor clut[16];
	sdk_subpic_clut_from_bytes(clut_bytes.data(), clut);
	SDKSubpicBlend blend;
	sdk_subpic_blend_init(&blend, &surface, &unit.states[0], clut, nullptr, 160, 120,
		config.width, config.height);
	const auto expected = [&](const std::vector<uint8_t> &yuy2, bool layer,
	                          bool filter = false) {
		std::vector<uint8_t> planes(160 * 120 + 2 * 80 * 60);
		for (uint32_t y = 0; y < 120; ++y) {
			for (uint32_t x = 0; x < 160; ++x)
				planes[y * 160 + x] = yuy2[(y * 160 + x) * 2];
			if (y & 1)
				continue;
			for (uint32_t x = 0; x < 80; ++x) {
				planes[160 * 120 + (y / 2) * 80 + x] = yuy2[(y * 160 + x * 2) * 2 + 1];
				planes[160 * 120 + 80 * 60 + (y / 2) * 80 + x] = yuy2[(y * 160 + x * 2) * 2 + 3];
			}
		}
		mo::Frame frame;
		frame.width = 160; frame.height = 120;
		frame.y = planes.data(); frame.cb = planes.data() + 160 * 120;
		frame.cr = frame.cb + 80 * 60;
		frame.y_pitch = 160; frame.chroma_pitch = 80;
		mo::Job job;
		job.width = config.width; job.height = config.height; job.format = config.format;
		job.pitch = config.pitch; job.flags = config.flags; job.depth = layout.depth;
		mo::Converter converter;
		mo::Layer out_layer;
		blend.filter = filter ? 1 : 0;
		out_layer.blend = &blend;
		std::vector<uint8_t> out(layout.picture_bytes);
		assert(converter.convert(job, frame, out.data(), nullptr,
			layer ? &out_layer : nullptr) == 0);
		assert(!layer || out_layer.drawn);
		return out;
	};

	Session s(mpeg2, 2, 160, 120, &config);
	s.config_layer(sp::flag_hold_last);
	s.clut(clut_words());
	s.unit(unit_bytes);
	assert(s.decode());
	auto reply = s.present();
	uint32_t flags = get32(reply + 44);
	assert((flags & (flag_presented | flag_output_pending | sp::result_shown)) ==
	       (flag_presented | flag_output_pending | sp::result_shown));
	assert(!(flags & (1u << 15)));
	const auto first = expected(reference[0], true);
	assert(s.slot(0) == first);
	assert(first != expected(reference[0], false));
	const uint64_t written = s.page_value(6, 0);

	// REFRESH without the unit: the held copy, unblended, in slot 1.
	s.sub(sp::cmd_clear, {});
	reply = s.refresh();
	flags = get32(reply + 44);
	assert((flags & (flag_presented | flag_output_pending | (1u << 15))) ==
	       (flag_presented | flag_output_pending | (1u << 15)));
	assert(!(flags & sp::result_shown));
	assert(s.slot(1) == expected(reference[0], false));
	assert(s.page_value(6, 0) == written);
	assert(s.page_value(2, 2) == 1);

	s.unit(unit_bytes);
	assert(s.decode());
	s.present();
	assert(s.slot(0) == expected(reference[1], true));

	// FILTER (firmware 3.0.0-rc1): the 160x120 raster shown at 120x90 is
	// averaged, not sampled. The unit's edges fall inside output pixels, so
	// the picture differs from the nearest one, and it is the card's
	// arithmetic byte for byte. REFRESH after the CONFIG redraws the held
	// picture with the new setting.
	s.config_layer(sp::flag_hold_last | sp::flag_filter);
	reply = s.refresh();
	const uint32_t refresh_slot = (get32(reply + 44) & (1u << 15)) ? 1 : 0;
	assert(get32(reply + 44) & sp::result_shown);
	const auto filtered = expected(reference[1], true, true);
	assert(s.slot(refresh_slot) == filtered);
	assert(filtered != expected(reference[1], true));
	assert(s.status7().v[3] & sp::support_filter);
	// A CONFIG without FILTER turns it off again.
	s.config_layer(sp::flag_hold_last);
	reply = s.refresh();
	assert(s.slot((get32(reply + 44) & (1u << 15)) ? 1 : 0) == expected(reference[1], true));
}

// A motion menu looping back (the firmware guide's "Looping menus"): the
// jump needs no CLEAR. A unit sent before the first picture shows on every
// pass; a highlight that started partway through a pass (a button move) is
// not on the earlier pictures of the next pass unless it is sent again
// with an all-ones start on the jump, before the held PRESENT.
void check_looping_menu(const std::vector<uint8_t> &looped)
{
	for (const bool resend : {false, true}) {
		Session s(looped, 2, 160, 120);
		s.config_layer(sp::flag_hold_last);
		s.clut(clut_words());
		Spu menu = solid(10, 10, 140, 100, 0);
		menu.contrast = 0x0000;                  // the background clear: only buttons show
		s.unit(build_spu(menu));
		const uint32_t colcon = 0x00020000 | 0x000f;
		unsigned pass = 0, index = 0, jumps = 0, pictures = 0;
		while (s.decode()) {
			if (s.decode_flags & sp::result_pts_jump) {
				jumps++;
				pass++;
				index = 0;
				if (resend)
					s.highlight(30, 59, 20, 39, colcon);
			}
			if (pass == 0 && index == 5)
				s.highlight(30, 59, 20, 39, colcon);   // the viewer moves to a button
			const auto *reply = s.present();
			assert(get32(reply + 44) & sp::result_shown);   // the menu's unit, every pass
			const bool lit = (s.status7().flags & sp::status_highlight) != 0;
			const bool expect = pass == 0 ? index >= 5 : resend || index >= 5;
			assert(lit == expect);
			index++;
			pictures++;
		}
		assert(jumps == 1 && pictures >= 40);
		assert(s.status7().v[0] == ((uint64_t(1) << 32) | 1));   // one unit, never sent again
	}
}
} // namespace

int main(int argc, char **argv)
{
	assert(argc == 5);
	const auto mpeg1 = read_all(argv[1]);
	check_commands(mpeg1);
	check_untimed(mpeg1);
#ifdef AMIBERRY_WITH_FFMPEG
	const auto mpeg2 = read_all(argv[2]);
	check_timed(mpeg2);
	check_pts_jump(read_all(argv[3]));
	check_refresh(mpeg2);
	check_shared(mpeg2);
	check_looping_menu(read_all(argv[4]));
#else
	(void)argv;
	std::puts("FFmpeg is not available: the MPEG-2 subpicture checks are skipped");
#endif
	return 0;
}
