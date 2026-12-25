// The RDRAM spans the renderer integration marks for each accepted RDP
// command (rdp_rdram_access.hpp): texture loads read from the texture image as
// Renderer::load_tile does, drawing reads the colour image (and the depth
// image when Z is compared or updated) down to the scissor and writes the rows
// its primitives cover, and state the tracker has not seen marks all of RDRAM.
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "rdp_rdram_access.hpp"

using namespace RDP::detail;

static int failures;

#define CHECK(cond) do { if (!(cond)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); ++failures; } } while (0)

struct Recorder
{
	std::vector<RdramSpan> spans;
	std::vector<RdramAccess> access;
	void operator()(uint32_t address, uint32_t length, RdramAccess kind)
	{
		spans.push_back(RdramSpan{ address, length });
		access.push_back(kind);
	}
	void clear() { spans.clear(); access.clear(); }
	bool is(size_t i, RdramAccess kind, uint32_t address, uint32_t length) const
	{
		return i < spans.size() && access[i] == kind && spans[i].address == address && spans[i].length == length;
	}
};

static void feed(RdramAccessTracker &tracker, Recorder &rec, uint32_t w0, uint32_t w1, uint32_t generation = 0)
{
	const uint32_t words[2] = { w0, w1 };
	tracker.observe(words, generation, rec);
}

static uint32_t op(unsigned code) { return uint32_t(code) << 24; }

// SetTextureImage: format RGBA, size, width - 1, address.
static void set_texture_image(RdramAccessTracker &t, Recorder &r, unsigned size, unsigned width, uint32_t address)
{
	feed(t, r, op(0x3d) | (size << 19) | (width - 1), address);
}

static uint32_t st(unsigned s, unsigned t) { return (s << 12) | t; }

static void test_texture_loads()
{
	RdramAccessTracker t;
	Recorder r;
	set_texture_image(t, r, 2, 64, 0x100000);
	CHECK(r.spans.empty());

	// LoadBlock of 1024 16-bit texels: 2048 bytes from the image start, read only.
	feed(t, r, op(0x33) | st(0, 0), (7u << 24) | st(1023, 0));
	CHECK(r.spans.size() == 1 && r.spans[0].address == 0x100000 && r.spans[0].length == 2048);
	CHECK(r.access[0] == RdramAccess::Load);

	// LoadBlock starting at texel 16 of row 2 (block t is in rows).
	r.clear();
	feed(t, r, op(0x33) | st(16, 2), st(16 + 255, 0));
	CHECK(r.spans.size() == 1 && r.spans[0].address == 0x100000 + 2 * (16 + 64 * 2) && r.spans[0].length == 512);

	// The renderer skips empty and oversized blocks; nothing is read.
	r.clear();
	feed(t, r, op(0x33) | st(0, 0), st(2048, 0));
	feed(t, r, op(0x33) | st(5, 0), st(3, 0));
	CHECK(r.spans.empty());

	// LoadTile rows 8..15, texels 0..31 (10.2 coordinates): from row 8's start
	// to row 15's 32nd texel, padding between rows included.
	feed(t, r, op(0x34) | st(0, 8 << 2), st(31 << 2, 15 << 2));
	CHECK(r.spans.size() == 1);
	CHECK(r.spans[0].address == 0x100000 + 64 * 8 * 2);
	CHECK(r.spans[0].length == (7 * 64 + 32) * 2);

	// An inverted tile reads nothing.
	r.clear();
	feed(t, r, op(0x34) | st(0, 8 << 2), st(31 << 2, 4 << 2));
	CHECK(r.spans.empty());

	// LoadTLUT of 256 16-bit entries.
	feed(t, r, op(0x30) | st(0, 0), st(255 << 2, 0));
	CHECK(r.spans.size() == 1 && r.spans[0].address == 0x100000 && r.spans[0].length == 512);

	// Unaligned spans widen to whole doublewords.
	r.clear();
	set_texture_image(t, r, 1, 100, 0x200003);
	feed(t, r, op(0x34) | st(0, 0), st(4 << 2, 0));
	CHECK(r.spans.size() == 1 && r.spans[0].address == 0x200000 && r.spans[0].length == 8);

	// 4-bit images are counted as 8-bit; 32-bit as four bytes a texel.
	r.clear();
	set_texture_image(t, r, 0, 64, 0x300000);
	feed(t, r, op(0x33) | st(0, 0), st(127, 0));
	set_texture_image(t, r, 3, 64, 0x300000);
	feed(t, r, op(0x33) | st(0, 0), st(127, 0));
	CHECK(r.spans.size() == 2 && r.spans[0].length == 128 && r.spans[1].length == 512);
}

static void test_unknown_state()
{
	RdramAccessTracker t;
	Recorder r;
	// No SetTextureImage yet: the load could read anywhere.
	feed(t, r, op(0x34) | st(0, 0), st(4 << 2, 0));
	CHECK(r.spans.size() == 1 && r.spans[0].address == 0 && r.spans[0].length == RdramAccessAll);

	// Drawing with no colour image or scissor marks everything too.
	r.clear();
	feed(t, r, op(0x36), 0);
	CHECK(r.spans.size() == 1 && r.spans[0].length == RdramAccessAll);

	// forget() returns to that state.
	set_texture_image(t, r, 2, 64, 0x100000);
	t.forget();
	r.clear();
	feed(t, r, op(0x33) | st(0, 0), st(15, 0));
	CHECK(r.spans.size() == 1 && r.spans[0].length == RdramAccessAll);
}

static void set_frame(RdramAccessTracker &t, Recorder &r, bool z)
{
	feed(t, r, op(0x3f) | (2u << 19) | (320 - 1), 0x200000); // 16-bit colour, width 320
	feed(t, r, op(0x3e), 0x300000);                             // depth image
	feed(t, r, op(0x2d) | st(0, 0), st(320 << 2, 0x3bd));       // scissor to y 239.25
	feed(t, r, op(0x2f), z ? 0x30 : 0);                         // Z compare and update
}

// The words of a primitive from Y `top` to `bottom` (10.2); a triangle's
// (0x08-0x0f) may be negative. Its X coordinates do not matter here.
static void draw(RdramAccessTracker &t, Recorder &r, unsigned code, int top, int bottom, uint32_t generation)
{
	const uint32_t mask = code < 0x10 ? 0x3fff : 0xfff;
	feed(t, r, op(code) | (uint32_t(bottom) & mask), uint32_t(top) & mask, generation);
}

static void test_images()
{
	const uint32_t row = 320 * 2, image = row * 240;
	RdramAccessTracker t;
	Recorder r;
	set_frame(t, r, false);
	CHECK(r.spans.empty());

	// A fill rectangle over rows 10..19: the colour image is read down to the
	// scissor, and written only in those rows. Not the depth image.
	draw(t, r, 0x36, 10 << 2, 19 << 2, 5);
	CHECK(r.spans.size() == 2);
	CHECK(r.is(0, RdramAccess::Image, 0x200000, image));
	CHECK(r.is(1, RdramAccess::Write, 0x200000 + 10 * row, 10 * row));

	// Drawing inside rows already marked in this guard generation marks
	// nothing; drawing past them marks what is new, on either side.
	draw(t, r, 0x24, 12 << 2, 15 << 2, 5);
	CHECK(r.spans.size() == 2);
	draw(t, r, 0x08, 8 << 2, 30 << 2, 5);
	CHECK(r.spans.size() == 4);
	CHECK(r.is(2, RdramAccess::Write, 0x200000 + 8 * row, 2 * row));
	CHECK(r.is(3, RdramAccess::Write, 0x200000 + 20 * row, 10 * row));

	// After a retire (new generation) both are marked again. A triangle's part
	// of a row counts as the row.
	r.clear();
	draw(t, r, 0x0c, (30 << 2) + 3, (31 << 2) + 1, 6);
	CHECK(r.spans.size() == 2);
	CHECK(r.is(0, RdramAccess::Image, 0x200000, image));
	CHECK(r.is(1, RdramAccess::Write, 0x200000 + 30 * row, 2 * row));

	// The scissor bounds the rows: a triangle from above the image to far
	// below it, with Z. The depth image is marked too, at two bytes a pixel.
	r.clear();
	feed(t, r, op(0x2f), 0x10, 6);
	draw(t, r, 0x0d, -400, 4000, 6);
	CHECK(r.spans.size() == 4);
	CHECK(r.is(0, RdramAccess::Image, 0x200000, image));
	CHECK(r.is(1, RdramAccess::Image, 0x300000, image));
	CHECK(r.is(2, RdramAccess::Write, 0x200000, image));
	CHECK(r.is(3, RdramAccess::Write, 0x300000, image));

	// So does its upper edge, and a primitive outside it writes nothing.
	r.clear();
	feed(t, r, op(0x2d) | st(0, 100 << 2), st(320 << 2, 120 << 2), 6);
	draw(t, r, 0x24, 0, 99 << 2, 6);
	CHECK(r.spans.size() == 2 && r.access[0] == RdramAccess::Image && r.access[1] == RdramAccess::Image);
	r.clear();
	draw(t, r, 0x24, 0, 239 << 2, 6);
	CHECK(r.is(0, RdramAccess::Write, 0x200000 + 100 * row, 20 * row));
	CHECK(r.is(1, RdramAccess::Write, 0x300000 + 100 * row, 20 * row));

	// A new colour image is marked at once in the same generation.
	r.clear();
	feed(t, r, op(0x2d), st(320 << 2, 0x3bd), 6);
	feed(t, r, op(0x3f) | (3u << 19) | (160 - 1), 0x280000, 6);
	draw(t, r, 0x0a, 0, 239 << 2, 6);
	CHECK(r.spans.size() == 4 && r.is(0, RdramAccess::Image, 0x280000, 160 * 4 * 240));
	CHECK(r.is(2, RdramAccess::Write, 0x280000, 160 * 4 * 239));

	// An I4 colour image is one byte a pixel in the renderer, as I8.
	r.clear();
	feed(t, r, op(0x3f) | (0u << 19) | (320 - 1), 0x2c0000, 6);
	draw(t, r, 0x0a, 0, 4000, 6);
	CHECK(r.spans.size() == 4 && r.is(2, RdramAccess::Write, 0x2c0000, 320 * 240));

	// Commands that neither load nor draw mark nothing.
	r.clear();
	feed(t, r, op(0x35), 0, 6); // SetTile
	feed(t, r, op(0x3c), 0, 6); // SetCombine
	feed(t, r, op(0x29), 0, 6); // SyncFull
	CHECK(r.spans.empty());
}

static void put(uint8_t *payload, unsigned slot, uint32_t value)
{
	for (unsigned i = 0; i < 4; i++)
		payload[4 * slot + i] = uint8_t(value >> (8 * i));
}

static void test_restore()
{
	// Slot numbers follow CommandProcessor::transfer_live_state.
	uint8_t payload[5120] = {};
	put(payload, 1, 20 << 2);    // scissor ylo
	put(payload, 3, 0x3bd);      // scissor yhi
	put(payload, 32, 1);         // depth test
	put(payload, 35, 0x123400);  // texture image address
	put(payload, 36, 32);        // width
	put(payload, 38, 2);         // 16-bit
	put(payload, 39, 0x200000);  // colour image
	put(payload, 40, 0x300000);  // depth image
	put(payload, 41, 320);       // width
	put(payload, 43, 2);         // FBFormat::RGBA5551

	RdramAccessTracker t;
	Recorder r;
	t.restore(payload);
	feed(t, r, op(0x33) | st(0, 0), st(31, 0));
	CHECK(r.spans.size() == 1 && r.spans[0].address == 0x123400 && r.spans[0].length == 64);
	r.clear();
	draw(t, r, 0x0e, 0, 4000, 1);
	CHECK(r.spans.size() == 4);
	CHECK(r.is(0, RdramAccess::Image, 0x200000, 320 * 2 * 240));
	CHECK(r.is(2, RdramAccess::Write, 0x200000 + 20 * 640, 320 * 2 * 220));
	CHECK(r.is(3, RdramAccess::Write, 0x300000 + 20 * 640, 320 * 2 * 220));
}

int main()
{
	test_texture_loads();
	test_unknown_state();
	test_images();
	test_restore();
	std::printf("%s\n", failures ? "FAILED" : "ok");
	return failures ? 1 : 0;
}
