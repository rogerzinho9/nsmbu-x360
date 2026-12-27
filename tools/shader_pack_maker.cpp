// Compiles the shaders of a list, optimised, for tools/make_shader_pack.py, which joins what several of these write.
//
// usage: shader_pack_maker LIST VARIANTS START STEP OUTPUT RECORDS
//        shader_pack_maker join OUTPUT RECORDS PART...
// LIST is tools/list_shaders.py's. VARIANTS has a line for each way the game was seen to use a shader:
// "hash pixel alpha dimensions interpolators sizes fixed", as shader_cache.cpp logs it.
// OUTPUT: for each compiled shader and each known one (shader_pack.h), RecordHead and its record's words, in the PC's order.
// RECORDS: the compiled ones of earlier runs, which aren't compiled again; join adds the new ones. It then writes the pack,
// and reads it back.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

#include "shader_pack.h"

namespace {

struct Variant {
	int alpha;
	std::string dimensions, sizes, fixed;
	uint32_t interpolators;
};

// The number of bones that move a vertex, which is what the game's vertex shaders branch on.
constexpr uint32_t kBonesMost = 4;
// In vectors, as LatteShaderKey has them.
constexpr uint16_t MODEL_BLOCKS[] = { 0, 0x10, 0x10, 0x42, 0x29 }, BONES_BLOCK_MOST = 0x60;
constexpr uint32_t BONES_BLOCK = 2;

std::vector<LatteFixedConstant> read_fixed(const char *text)
{
	std::vector<LatteFixedConstant> all;
	unsigned kind, bank, index, channel, bits;
	int used;
	while (sscanf(text, "%x:%x:%x:%x:%x%n", &kind, &bank, &index, &channel, &bits, &used) == 5) {
		all.push_back({ (uint8_t)kind, (uint8_t)bank, (uint16_t)index, (uint8_t)channel, bits });
		text += used;
		text += *text == ',';
	}
	return all;
}

// The microcode's hash as the 360 takes it, of big-endian words.
uint64_t code_hash(const std::vector<uint8_t> &code)
{
	std::vector<uint32_t> words((code.size() + 7) / 8 * 2);
	for (size_t i = 0; i < code.size(); i++)
		words[i / 4] |= (uint32_t)code[i] << (24 - i % 4 * 8);
	return shader_hash(words.data(), words.size());
}

// The optimiser's time grows much faster than the shader: past this one is left as the compiler makes it.
constexpr unsigned kSecondsMost = 20;

// The shader's record, optimised in a process of its own, so that it can be stopped; empty if it took too long.
std::vector<uint32_t> optimised(const LatteShaderKey &key, const uint32_t *registers, const std::vector<uint8_t> &code,
	const LatteShader &shader)
{
	int ends[2];
	if (pipe(ends))
		return {};
	const pid_t child = fork();
	if (child == 0) {
		alarm(kSecondsMost);
		char why[256];
		LatteShader copy = shader;
		const std::vector<uint32_t> record =
			shader_pack_write(shader_compile(key, registers, code.data(), (uint32_t)code.size(), copy, true, why, sizeof why));
		FILE *const to = fdopen(ends[1], "wb");
		fwrite(record.data(), 4, record.size(), to);
		fclose(to);
		_exit(0);
	}
	close(ends[1]);
	std::vector<uint32_t> record;
	uint32_t word;
	FILE *const from = fdopen(ends[0], "rb");
	while (fread(&word, 4, 1, from) == 1)
		record.push_back(word);
	fclose(from);
	int status = 1;
	waitpid(child, &status, 0);
	return status ? std::vector<uint32_t>() : record;
}

struct RecordHead {
	uint64_t hash;
	// The shader's in the list, so that alike ones end up next to each other.
	uint32_t known, number, words;
	uint32_t zero;
};
struct Record {
	RecordHead head;
	std::vector<uint32_t> words;
};

std::vector<Record> read_records(const char *path)
{
	std::vector<Record> all;
	FILE *const file = fopen(path, "rb");
	Record record;
	while (file && fread(&record.head, sizeof record.head, 1, file) == 1) {
		record.words.resize(record.head.words);
		if (fread(record.words.data(), 4, record.words.size(), file) != record.words.size())
			break;
		all.push_back(record);
	}
	if (file)
		fclose(file);
	return all;
}

void write_record(FILE *file, uint64_t hash, bool known, uint32_t number, const std::vector<uint32_t> &words)
{
	const RecordHead head = { hash, known, number, (uint32_t)words.size(), 0 };
	fwrite(&head, sizeof head, 1, file);
	fwrite(words.data(), 4, words.size(), file);
}

std::vector<uint8_t> lz4_pack(const std::vector<uint8_t> &in)
{
	constexpr int LEAST = 4, FARTHEST = 65535, TRIES = 4096, HASH_BITS = 15;
	const int size = (int)in.size();
	std::vector<int> heads(1 << HASH_BITS, -1), before(in.size(), -1);
	std::vector<uint8_t> out;
	const auto place = [&](int at) {
		uint32_t word;
		memcpy(&word, &in[at], 4);
		return word * 2654435761u >> (32 - HASH_BITS);
	};
	const auto add = [&](int at) {
		if (at + LEAST <= size)
			before[at] = heads[place(at)], heads[place(at)] = at;
	};
	const auto longest = [&](int at, int &from) {
		int best = 0;
		if (at + LEAST > size)
			return 0;
		int tries = TRIES;
		for (int i = heads[place(at)]; i >= 0 && at - i <= FARTHEST && tries--; i = before[i]) {
			int length = 0;
			while (at + length < size && in[i + length] == in[at + length])
				length++;
			if (length > best)
				best = length, from = i;
		}
		return best >= LEAST ? best : 0;
	};
	const auto more = [&](int count) {
		for (count -= 15; count >= 0; count -= 255)
			out.push_back((uint8_t)std::min(count, 255));
	};
	int literals = 0;
	const auto sequence = [&](int at, int match, int from) {
		out.push_back((uint8_t)(std::min(at - literals, 15) << 4 | (match ? std::min(match - LEAST, 15) : 0)));
		more(at - literals);
		out.insert(out.end(), in.begin() + literals, in.begin() + at);
		if (match) {
			out.push_back((uint8_t)(at - from));
			out.push_back((uint8_t)((at - from) >> 8));
			more(match - LEAST);
		}
		literals = at + match;
	};
	for (int at = 0; at < size;) {
		int from = 0, next = 0;
		const int match = longest(at, from);
		add(at);
		if (!match || longest(at + 1, next) > match + 1) {
			at++;
			continue;
		}
		sequence(at, match, from);
		for (int i = at + 1; i < at + match; i++)
			add(i);
		at += match;
	}
	if (literals < size)
		sequence(size, 0, 0);
	return out;
}

bool write_pack(const std::string &path, const std::vector<ShaderPlace> &places, const std::vector<ShaderPlace> &known,
	const std::vector<ShaderChunk> &chunks, const std::vector<uint8_t> &packed, bool swapped)
{
	FILE *const file = fopen(path.c_str(), "wb");
	if (!file)
		return false;
	const auto word = [&](uint32_t value) {
		value = swapped ? __builtin_bswap32(value) : value;
		fwrite(&value, 4, 1, file);
	};
	const auto table = [&](const std::vector<ShaderPlace> &items) {
		for (const ShaderPlace &item : items) {
			const uint64_t hash = swapped ? __builtin_bswap64(item.hash) : item.hash;
			fwrite(&hash, 8, 1, file);
			word(item.at), word(item.bytes);
		}
	};
	for (const uint32_t value : { (uint32_t)SHADER_PACK_MAGIC, (uint32_t)SHADER_PACK_VERSION, (uint32_t)places.size(),
			 (uint32_t)known.size(), (uint32_t)chunks.size(), 0u, 0u, 0u })
		word(value);
	table(places);
	table(known);
	for (const ShaderChunk &chunk : chunks)
		word(chunk.at), word(chunk.bytes), word(chunk.offset), word(chunk.packed);
	fwrite(packed.data(), 1, packed.size(), file);
	return !fclose(file);
}

int join(int count, char **paths)
{
	std::map<uint64_t, Record> shaders;
	for (Record &record : read_records(paths[1]))
		shaders.insert({ record.head.hash, std::move(record) });
	std::vector<Record> known;
	std::set<std::pair<uint64_t, std::vector<uint32_t>>> once;
	for (int i = 2; i < count; i++)
		for (Record &record : read_records(paths[i])) {
			if (!record.head.known)
				shaders.insert({ record.head.hash, std::move(record) });
			else if (once.insert({ record.head.hash, record.words }).second)
				known.push_back(std::move(record));
		}
	FILE *const kept = fopen(paths[1], "wb");
	for (const auto &[hash, record] : shaders)
		write_record(kept, hash, false, record.head.number, record.words);
	fclose(kept);
	std::vector<const Record *> order;
	for (const auto &[hash, record] : shaders)
		order.push_back(&record);
	for (const Record &record : known)
		order.push_back(&record);
	std::stable_sort(order.begin(), order.end(), [](const Record *a, const Record *b) {
		return std::pair(a->head.known, a->head.number) < std::pair(b->head.known, b->head.number);
	});
	// The file is the 360's; one in this machine's order is read back.
	for (const bool swapped : { false, true }) {
		std::vector<ShaderPlace> places[2];
		std::vector<ShaderChunk> chunks;
		std::vector<uint8_t> packed, open;
		uint32_t at = 0;
		const uint32_t tables = (SHADER_PACK_HEADER_WORDS * 4) + (uint32_t)order.size() * sizeof(ShaderPlace);
		const auto close = [&] {
			if (open.empty())
				return;
			const std::vector<uint8_t> bytes = lz4_pack(open);
			chunks.push_back({ at - (uint32_t)open.size(), (uint32_t)open.size(), (uint32_t)packed.size(), (uint32_t)bytes.size() });
			packed.insert(packed.end(), bytes.begin(), bytes.end());
			open.clear();
		};
		for (const Record *record : order) {
			const uint32_t bytes = (uint32_t)record->words.size() * 4;
			if (open.size() + bytes > SHADER_CHUNK_BYTES)
				close();
			places[record->head.known].push_back({ record->head.hash, at, bytes });
			for (const uint32_t word : record->words) {
				const uint32_t value = swapped ? __builtin_bswap32(word) : word;
				open.insert(open.end(), (const uint8_t *)&value, (const uint8_t *)&value + 4);
			}
			at += bytes;
		}
		close();
		for (ShaderChunk &chunk : chunks)
			chunk.offset += tables + (uint32_t)(chunks.size() * sizeof(ShaderChunk));
		for (std::vector<ShaderPlace> &items : places)
			std::stable_sort(items.begin(), items.end(), [](const ShaderPlace &a, const ShaderPlace &b) { return a.hash < b.hash; });
		const std::string path = std::string(paths[0]) + (swapped ? "" : ".check");
		if (!write_pack(path, places[0], places[1], chunks, packed, swapped))
			return 1;
		if (!swapped) {
			if (!shader_pack_open(path.c_str(), [](uint32_t bytes) { return malloc(bytes); }))
				return fprintf(stderr, "the pack doesn't open\n"), 1;
			for (const auto &[hash, record] : shaders) {
				CompiledShader read;
				if (!shader_pack_find(hash, read) || shader_pack_write(read) != record.words)
					return fprintf(stderr, "a shader isn't what went into the pack\n"), 1;
			}
			// tests/host/shader_pack_test.cpp reads it.
			if (!getenv("SHADER_PACK_CHECK"))
				remove(path.c_str());
		} else {
			printf("%zu %zu %zu %u\n", shaders.size(), known.size(), packed.size() >> 10, at >> 10);
		}
	}
	return 0;
}

}

int main(int argc, char **argv)
{
	if (argc > 4 && !strcmp(argv[1], "join"))
		return join(argc - 2, argv + 2);
	FILE *const list = argc == 7 ? fopen(argv[1], "rb") : nullptr, *const seen = list ? fopen(argv[2], "r") : nullptr;
	FILE *const output = seen ? fopen(argv[5], "wb") : nullptr;
	if (!output)
		return fprintf(stderr, "usage: shader_pack_maker LIST VARIANTS START STEP OUTPUT RECORDS\n"), 2;
	std::multimap<uint64_t, Variant> variants;
	unsigned long long hash;
	int pixel, alpha;
	unsigned interpolators;
	char dimensions[64], sizes[256], fixed[256];
	while (fscanf(seen, "%llx %d %d %63s %x %255s %255s", &hash, &pixel, &alpha, dimensions, &interpolators, sizes, fixed) == 7)
		variants.insert({ hash, { alpha, dimensions, sizes, fixed, interpolators } });
	const int start = atoi(argv[3]), step = atoi(argv[4]);
	std::set<uint64_t> done;
	std::map<uint64_t, std::vector<uint32_t>> earlier;
	for (Record &record : read_records(argv[6]))
		earlier[record.head.hash] = std::move(record.words);
	uint32_t head[3], failed = 0, slow = 0;
	for (int number = 0; fread(head, 4, 3, list) == 3; number++) {
		LatteShaderKey plain;
		plain.pixel = head[0];
		std::vector<uint32_t> registers(head[1]);
		std::vector<uint8_t> code(head[2]);
		if (fread(plain.dimensions, 1, LATTE_TEXTURE_UNITS, list) != LATTE_TEXTURE_UNITS ||
			fread(registers.data(), 4, head[1], list) != head[1] || fread(code.data(), 1, head[2], list) != head[2])
			return fprintf(stderr, "%s is cut short\n", argv[1]), 2;
		if (number % step != start)
			continue;
		registers.resize(registers.size() + 64);
		std::vector<LatteShaderKey> keys = { plain };
		LatteShader facts;
		const bool branches = !plain.pixel && latte_shader_translate(plain, registers.data(), code.data(), head[2], facts) &&
			!facts.branch_constants.empty();
		if (branches && facts.branch_constants.size() == 1)
			for (uint32_t bones = 0; bones <= kBonesMost; bones++) {
				LatteShaderKey key = plain;
				key.fixed = facts.branch_constants;
				key.fixed[0].bits = bones;
				keys.push_back(key);
			}
		// What tells the title so: it asks with the sizes of a model's blocks, and the bones' is of several. It draws with
		// one of the above, so these needn't be compiled.
		const size_t asked_first = keys.size();
		if (branches)
			for (uint16_t size = 0x10; size <= BONES_BLOCK_MOST; size += 0x10) {
				LatteShaderKey key = plain;
				std::copy(std::begin(MODEL_BLOCKS), std::end(MODEL_BLOCKS), key.block_sizes);
				key.block_sizes[BONES_BLOCK] = size;
				keys.push_back(key);
			}
		const size_t asked_last = keys.size();
		const auto [first, last] = variants.equal_range(code_hash(code));
		for (auto it = first; it != last; ++it) {
			LatteShaderKey key = plain;
			key.alpha_function = (uint8_t)it->second.alpha;
			key.interpolators = it->second.interpolators;
			for (int unit = 0; unit < LATTE_TEXTURE_UNITS && unit < (int)it->second.dimensions.size(); unit++)
				key.dimensions[unit] = (uint8_t)(it->second.dimensions[unit] - '0');
			const char *at = it->second.sizes.c_str();
			for (uint16_t &size : key.block_sizes) {
				char *end;
				size = (uint16_t)strtoul(at, &end, 16);
				at = *end == ',' ? end + 1 : end;
			}
			key.fixed = read_fixed(it->second.fixed.c_str());
			keys.push_back(key);
		}
		for (size_t asked = 0; asked < keys.size(); asked++) {
			const LatteShaderKey &key = keys[asked];
			LatteShader shader;
			if (!latte_shader_translate(key, registers.data(), code.data(), head[2], shader)) {
				failed++;
				continue;
			}
			const uint64_t spirv = shader_hash(shader.spirv.data(), shader.spirv.size());
			if (asked >= asked_first && asked < asked_last && !earlier.contains(spirv) && !done.contains(spirv)) {
				write_record(output, shader_known_hash(key, registers.data(), code.data(), head[2], code_hash(code)), true,
					(uint32_t)number, shader_known_write(key, { shader, spirv, false }));
				continue;
			}
			const bool first_time = done.insert(spirv).second;
			char why[256] = "";
			std::vector<uint32_t> &record = earlier[spirv];
			const LatteShader unpacked = shader;
			if (record.empty())
				record = optimised(key, registers.data(), code, shader);
			if (record.empty()) {
				slow++;
				record = shader_pack_write(
					shader_compile(key, registers.data(), code.data(), head[2], shader, false, why, sizeof why));
			}
			CompiledShader compiled;
			// One made for each number of bones is done, if not with its branches.
			const bool good = shader_pack_read(record.data(), record.size(), compiled) && !compiled.failed;
			KnownShader known = { unpacked, spirv, compiled.packed };
			if (good && compiled.packed) {
				LatteShaderKey again = key;
				again.pack = true;
				if (!latte_shader_translate(again, registers.data(), code.data(), head[2], known.facts))
					continue;
				// They tell the title to make it for a draw's constants instead, and only the first translation finds them.
				known.facts.branch_constants = unpacked.branch_constants;
			}
			write_record(output, shader_known_hash(key, registers.data(), code.data(), head[2], code_hash(code)), true, (uint32_t)number,
				shader_known_write(key, known));
			if (!first_time)
				continue;
			failed += !good && (key.pixel || keys.size() == 1 || !key.fixed.empty());
			write_record(output, spirv, false, (uint32_t)number, record);
		}
	}
	fclose(output);
	printf("%zu %u %u\n", done.size(), failed, slow);
	return 0;
}
