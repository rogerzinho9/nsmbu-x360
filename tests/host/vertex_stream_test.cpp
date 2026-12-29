// Runs src/render/vertex_stream.cpp on the PC with a GPU that reads two frames late: what a draw is given must hold its
// vertices till then, and a scene whose few lasting models are spread over many others' parts must not fill the memory.
// usage: c++ -std=c++20 -fms-extensions -Itests/host/stubs -Iinclude -Isrc -Isrc/render -idirafter
// ../../tools/xsdk/include tests/host/vertex_stream_test.cpp -o T && T
#include <sys/mman.h>

#include <cstdio>
#include <cstdlib>
#include <deque>

#include "../../src/render/vertex_stream.cpp"

static uint64_t g_test_frame = 1000;
static uint32_t g_free_mb = 60;
static uint8_t *g_block;
static uint32_t g_block_used;
constexpr uint32_t BLOCK = 4 << 20;

static void *low(size_t bytes)
{
	void *const memory = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
	return memory == MAP_FAILED ? nullptr : memory;
}
GpuUpload gpu_upload_take(uint32_t bytes)
{
	bytes = (bytes + 31) & ~31u;
	if (g_block_used + bytes > BLOCK)
		return {};
	uint8_t *const at = g_block + g_test_frame % 3 * BLOCK + g_block_used;
	g_block_used += bytes;
	return { (volatile uint32_t *)at, (uint32_t)(uintptr_t)at };
}
uint64_t gpu_upload_frame() { return g_test_frame; }
uint64_t gpu_upload_round() { return g_test_frame; }
GuestMemoryUse guest_memory_use()
{
	GuestMemoryUse use = {};
	use.free_mb = g_free_mb;
	return use;
}
bool guest_memory_make_room() { return false; }
bool guest_memory_is_on_demand() { return true; }
static uint32_t g_file;
uint32_t streamed_read(uint32_t, uint32_t address, uint32_t) { return g_file + address - X360_STREAMED_BASE; }
void streamed_done() {}
bool streamed_later(uint32_t, uint32_t) { return false; }
bool streamed_quick() { return true; }
extern "C" {
volatile uint32_t *xsdk_gpu_alloc(uint32_t bytes)
{
	if (g_free_mb < 2 + (bytes >> 20))
		return nullptr;
	g_free_mb -= bytes >> 20;
	return (volatile uint32_t *)low(bytes);
}
void xsdk_gpu_free(volatile uint32_t *memory)
{
	// Read after this, it faults.
	for (const Part &part : g_parts)
		if (part.words == memory) {
			g_free_mb += part.bytes >> 20;
			munmap((void *)memory, part.bytes);
		}
}
uint32_t xsdk_gpu_address(const volatile uint32_t *memory) { return (uint32_t)(uintptr_t)memory; }
void xsdk_gpu_invalidate(uint32_t, uint32_t) {}
void xsdk_gpu_stats(XsdkGpuStats *stats) { *stats = {}; }
}

constexpr uint32_t MODELS = 6000, STRIDE = 12;
struct Model {
	uint32_t at, count;
};
struct Read {
	uint64_t frame;
	uint32_t address, from, bytes;
};

// The numbers taken from tables must be those worked out one by one.
static bool quick_as_slow()
{
	uint32_t seed = 7, quick_ones = 0;
	for (uint32_t round = 0; round < 400000; round++) {
		const auto next = [&] { return (seed = seed * 1664525 + 1013904223) >> 8; };
		VertexAttribute attribute = {};
		attribute.format = next() % 20 | (next() & 1 ? ATTRIB_INTEGER : 0) | (next() & 1 ? ATTRIB_SIGNED : 0) | (next() % 4 ? 0 : ATTRIB_SCALED);
		attribute.endian = next() % 3;
		for (uint8_t &select : attribute.selects)
			select = next() % 8;
		uint8_t data[16];
		for (uint8_t &byte : data)
			byte = (uint8_t)(next() >> 3);
		// Floats that are numbers.
		if (FORMATS[attribute.format & 0x3F].floats)
			for (uint32_t i = 0; i < 16; i += 4)
				data[i] &= 0x3F;
		const bool shorts = fits_shorts(&attribute);
		QuickAttribute quick;
		if (!quick_attribute(&attribute, shorts, quick))
			continue;
		quick_ones++;
		float value[4];
		read_floats(data, attribute, value);
		uint32_t words[4];
		quick.read(data, words);
		for (uint32_t i = 0; i < 4; i++)
			if (words[i] != number_word(value[i], shorts, attribute.format & ATTRIB_SIGNED ? 32767.0f : 65535.0f)) {
				printf("wrong: format %X, endian %u, component %u: %X\n", attribute.format, attribute.endian, i, words[i]);
				return false;
			}
	}
	return quick_ones > 1000;
}

// The shapes of a model are ranges of the same buffers. Those whose first vertex and count come to the same when one is
// taken from the other's bits, as 62 and 250 and 50 and 246, were taken for one: a world's rocks were drawn with other vertices.
static bool ranges_apart(uint32_t *registers, const std::vector<VertexAttribute> &attributes, const std::vector<uint8_t> &inputs,
	const uint8_t *guest)
{
	for (uint32_t turn = 0; turn < 8; turn++, g_test_frame++) {
		g_block_used = 0;
		for (uint32_t first = 0; first < 64; first++) {
			const VertexRange range = { first, first ^ 196 };
			const VertexStreams *streams = nullptr;
			if (!vertex_streams_make(registers, attributes, inputs, range, 1, streams) || streams->streams[0].bytes != range.count * STRIDE ||
				memcmp((void *)(uintptr_t)streams->streams[0].address, guest + first * STRIDE, range.count * STRIDE)) {
				printf("wrong: %u vertices from %u on\n", range.count, first);
				return false;
			}
		}
	}
	return true;
}

int main()
{
	srand(1);
	g_block = (uint8_t *)low(3 * BLOCK);
	uint8_t *const guest = (uint8_t *)low(64 << 20);
	static Model models[MODELS];
	uint32_t used = 0;
	for (Model &model : models) {
		model = { used, 100 + (uint32_t)rand() % 700 };
		used += model.count * STRIDE;
	}
	for (uint32_t i = 0; i < used / 4; i++)
		((uint32_t *)guest)[i] = (uint32_t)rand();
	VertexAttribute position = {};
	position.format = 0x11 | 0x800;
	position.endian = 2;
	position.divisor = 1;
	position.selects[0] = 0, position.selects[1] = 1, position.selects[2] = 2, position.selects[3] = 5;
	const std::vector<VertexAttribute> attributes = { position };
	const std::vector<uint8_t> inputs = { 0 };
	static uint32_t registers[0x10000];
	std::deque<Read> reads;
	uint32_t most = 0, copied = 0, given_up = 0, checked = 0;
	bool good = true;
	const auto look = [&](uint64_t till) {
		for (; !reads.empty() && reads.front().frame + 2 <= till; reads.pop_front(), checked++)
			good = good && !memcmp((void *)(uintptr_t)reads.front().address, guest + reads.front().from, reads.front().bytes);
	};
	constexpr uint32_t FRAMES = 3000, SCENE = 20, LASTING = 300, PASSING = 350;
	for (uint32_t frame = 0; frame < FRAMES && good; frame++) {
		// Every 20th model stays once it is there, one more every few frames, so each part has some; the others change all
		// the time, as while Mario walks over the map.
		for (uint32_t i = 0; i < LASTING + PASSING; i++) {
			if (i < LASTING && i * 4 > frame)
				continue;
			const uint32_t which = i < LASTING ? i * 20 : (frame / SCENE * PASSING + i * 7) % MODELS;
			const Model &model = models[which];
			registers[ATTRIBUTE_BUFFERS] = (uint32_t)(uintptr_t)guest + model.at;
			registers[ATTRIBUTE_BUFFERS + 1] = model.count * STRIDE - 1;
			registers[ATTRIBUTE_BUFFERS + 2] = STRIDE << 11;
			const VertexStreams *streams;
			if (!vertex_streams_make(registers, attributes, inputs, { 0, model.count }, 1, streams) || streams->count != 1) {
				printf("FAIL: frame %u: a draw without its vertices\n", frame);
				return 1;
			}
			reads.push_back({ g_test_frame, streams->streams[0].address, model.at, model.count * STRIDE });
		}
		most = std::max(most, vertex_stream_kept_bytes());
		if (frame > FRAMES / 2) {
			const VertexTotals totals = vertex_stream_totals();
			copied += totals.copied;
			given_up += totals.given_up;
		} else {
			(void)vertex_stream_totals();
		}
		vertex_stream_trim(false);
		// The next frame waits till the GPU is done with the one that used its block.
		look(++g_test_frame);
		g_block_used = 0;
	}
	// From the file: nothing but the key tells such draws from each other.
	g_file = (uint32_t)(uintptr_t)guest;
	registers[ATTRIBUTE_BUFFERS] = X360_STREAMED_BASE;
	registers[ATTRIBUTE_BUFFERS + 1] = (1 << 20) - 1;
	good = good && quick_as_slow() && ranges_apart(registers, attributes, inputs, guest);
	const uint32_t each = copied / (FRAMES / 2);
	good = good && most <= 24 << 20 && each < 60 && given_up;
	printf("%s: kept vertices, %u reads by the GPU, %u MB at most, %u of 650 draws copied a frame, %u parts given up\n",
		good ? "PASS" : "FAIL", checked, most >> 20, each, given_up);
	return !good;
}
