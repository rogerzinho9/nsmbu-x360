#include "latte_shader.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <tuple>

#include "spirv_builder.h"

namespace {

using B = SpirvBuilder;
using Words = B::Words;

// Rows of the register array past the shader's own 128.
enum {
	kAddress = 128,
	// x is above 0 once the pixel is discarded.
	kKill = 129,
	kPosition = 130,
	kDepth = 131,
	kColors = 132,
	kParams = 140,
	kPredicate = 172,
	kRegisters = 173,
};
enum { kConstantLimit = 224 };
// What xsdk's compiler may add for the shader's literals, when a block is cut to make room.
constexpr uint32_t kLiteralRoom = 24;
enum { kColorTargets = 4 };

struct Refusal {
	std::string why;
};

[[noreturn]] void refuse(const char *what, uint32_t value)
{
	char text[96];
	snprintf(text, sizeof text, "%s 0x%x", what, (unsigned)value);
	throw Refusal{ text };
}

// One float: a component of a vector, a scalar, or a constant.
struct Lane {
	uint32_t id = 0;
	uint8_t component = 0, width = 1;
	bool constant = false;
	float value = 0;
	// The literal's own bits, for the integer operations that go by them.
	uint32_t bits = 0;
	// The place in Translator::uniforms_ of the one constant this was worked out from; -1 for none or several.
	int uniform = -1;
	// The place in uniforms_ of the constant these are bits of, as LatteBitField says; -1 for no such thing.
	int bits_of = -1;
	uint8_t low = 0, bit_width = 0, up = 0;
	bool is_signed = false;
};

using Lanes = std::vector<Lane>;

Lane constant_lane(float value)
{
	Lane lane;
	lane.constant = true;
	lane.value = value;
	std::memcpy(&lane.bits, &value, sizeof value);
	return lane;
}

// Bits that are a denormal, or a negative NaN, are an integer.
Lane literal_lane(uint32_t bits)
{
	Lane lane;
	std::memcpy(&lane.value, &bits, sizeof bits);
	const uint32_t exponent = bits >> 23 & 0xFF, mantissa = bits & 0x7FFFFF;
	if (mantissa && (exponent == 0 || exponent == 0xFF))
		lane.value = (float)(int32_t)bits;
	lane.constant = true;
	lane.bits = bits;
	return lane;
}

struct Source {
	uint32_t select, channel;
	bool relative, negate, absolute;
};

struct AluInstruction {
	bool three;
	uint32_t opcode, index_mode, predicate_select;
	uint32_t gpr, channel, unit, omod;
	bool clamp, write, updates_mask, updates_predicate;
	Source sources[3];
	uint32_t source_count;
};

struct Clause {
	uint32_t bank[2], base[2], size[2];
};

// Which channels of each register a basic block reads before writing, writes, and leaves for the blocks after it.
struct Block {
	uint32_t label;
	std::array<uint8_t, kRegisters> reads{}, writes{}, live{};
	std::vector<uint32_t> next;
};

void find_live(std::vector<Block> &blocks)
{
	std::map<uint32_t, size_t> at;
	for (size_t index = 0; index < blocks.size(); index++)
		at[blocks[index].label] = index;
	for (bool changed = true; changed;) {
		changed = false;
		for (size_t index = blocks.size(); index--;)
			for (const uint32_t next : blocks[index].next) {
				const Block &after = blocks[at.at(next)];
				for (uint32_t gpr = 0; gpr < kRegisters; gpr++) {
					const uint8_t wanted = after.reads[gpr] | (after.live[gpr] & ~after.writes[gpr]);
					changed = changed || (wanted & ~blocks[index].live[gpr]);
					blocks[index].live[gpr] |= wanted;
				}
			}
	}
}

class Translator {
public:
	Translator(const LatteShaderKey &key, const uint32_t *registers, const uint8_t *code, uint32_t bytes,
		LatteShader &shader, const LatteShader *collected, std::vector<Block> &blocks)
		: key_(key), header_(registers), code_(code), dwords_(bytes / 4), out_(shader), first_(collected),
		  flow_(blocks)
	{
	}

	void run()
	{
		b_.int_type();
		for (uint32_t n = 1; n <= 4; n++) {
			b_.floats(n);
			b_.bools(n);
		}
		enter(0);
		declare_constants();
		load_inputs();
		control_flow();
		if (!frames_.empty())
			throw Refusal{ "control flow left open" };
		write_outputs();
		// A register read before it's written is 0.
		if (loaded_.any())
			for (uint32_t gpr = 0; gpr < kRegisters; gpr++)
				if (loaded_.has(gpr))
					b_.prologue(B::Store, { variables_[gpr], zero4() });
		out_.spirv = b_.finish(key_.pixel, out_.writes_depth);
	}

private:
	struct Set {
		std::array<bool, kRegisters> in{};
		bool has(uint32_t at) const { return in[at]; }
		bool any() const { return std::any_of(in.begin(), in.end(), [](bool x) { return x; }); }
	};
	struct Frame {
		bool loop = false;
		// The open if's merge and else labels; 0 for none, and else_label 0 once in the else.
		uint32_t merge = 0, else_label = 0;
		uint32_t continue_label = 0, header = 0;
		// Nothing has branched in the loop yet: xsc takes its first branch for the loop's own test.
		bool untested = false;
		// The if's outcome is known: only one side is translated.
		bool always = false, never = false;
	};

	const LatteShaderKey &key_;
	const uint32_t *header_;
	const uint8_t *code_;
	uint32_t dwords_;
	LatteShader &out_;
	// The pass before, which found the constants the shader reads; null in that pass.
	const LatteShader *first_;
	// The first pass fills these in; the second stores only what they say is read later.
	std::vector<Block> &flow_;
	size_t block_ = SIZE_MAX;
	B b_;
	std::array<std::array<Lane, 4>, kRegisters> now_{};
	std::array<uint8_t, kRegisters> known_{}, dirty_{};
	std::array<uint32_t, kRegisters> variables_{};
	Set loaded_;
	std::array<Lane, 5> previous_{};
	std::vector<Frame> frames_;
	std::vector<LatteFixedConstant> uniforms_;
	// How many frames were open where the side being skipped started; 0 when nothing is skipped.
	size_t skipping_ = 0;
	uint32_t block_variable_ = 0;
	uint32_t samplers_[LATTE_TEXTURE_UNITS] = {}, sampler_types_[LATTE_TEXTURE_UNITS] = {};
	uint32_t indirect_[LATTE_UNIFORM_BLOCKS + 1] = {};
	bool has_kill_ = false;

	uint32_t word(uint32_t at) const
	{
		if (at >= dwords_)
			throw Refusal{ "runs past the end of the microcode" };
		const uint8_t *const p = code_ + at * 4;
		return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
	}

	// Values. Operands go in braces, which C++ evaluates in order: compilers differ on arguments, the ids would come
	// out in another order, and shaders.bin, made on the PC, is found by a hash of them.

	uint32_t zero4() { return b_.constant_vector(Words(4, b_.constant(0))); }

	uint32_t scalar(const Lane &lane)
	{
		if (lane.constant)
			return b_.constant(lane.value);
		return lane.width == 1 ? lane.id : b_.value(B::CompositeExtract, b_.float_type(), { lane.id, lane.component });
	}

	uint32_t vector(const Lanes &lanes)
	{
		const uint32_t n = (uint32_t)lanes.size();
		if (n == 1)
			return scalar(lanes[0]);
		if (std::all_of(lanes.begin(), lanes.end(), [](const Lane &lane) { return lane.constant; })) {
			Words scalars;
			for (const Lane &lane : lanes)
				scalars.push_back(b_.constant(lane.value));
			return b_.constant_vector(scalars);
		}
		uint32_t from[2] = {}, widths[2] = {}, sources = 0;
		Words picks;
		for (const Lane &lane : lanes) {
			if (lane.constant || lane.width == 1) {
				sources = 3;
				break;
			}
			uint32_t which = 0;
			while (which < sources && from[which] != lane.id)
				which++;
			if (which == sources) {
				if (++sources > 2)
					break;
				from[which] = lane.id;
				widths[which] = lane.width;
			}
			picks.push_back(which << 8 | lane.component);
		}
		if (sources > 2) {
			Words scalars;
			for (const Lane &lane : lanes)
				scalars.push_back(scalar(lane));
			return b_.value(B::CompositeConstruct, b_.floats(n), scalars);
		}
		bool whole = sources == 1 && widths[0] == n;
		Words operands{ from[0], sources == 2 ? from[1] : from[0] };
		for (uint32_t at = 0; at < n; at++) {
			whole = whole && picks[at] == at;
			operands.push_back((picks[at] >> 8 ? widths[0] : 0) + (picks[at] & 0xFF));
		}
		return whole ? from[0] : b_.value(B::VectorShuffle, b_.floats(n), operands);
	}

	static Lanes split(uint32_t id, uint32_t n)
	{
		Lanes lanes(n);
		for (uint32_t at = 0; at < n; at++) {
			lanes[at].id = id;
			lanes[at].component = (uint8_t)at;
			lanes[at].width = (uint8_t)n;
		}
		return lanes;
	}

	uint32_t fill(uint32_t n, float value) { return vector(Lanes(n, constant_lane(value))); }
	uint32_t binary(B::Op op, uint32_t n, const Words &sides)
	{
		return b_.value(op, b_.floats(n), sides);
	}
	uint32_t compare(B::Op op, uint32_t n, const Words &sides)
	{
		return b_.value(op, b_.bools(n), sides);
	}
	uint32_t select(uint32_t n, const Words &condition_yes_no)
	{
		return b_.value(B::Select, b_.floats(n), condition_yes_no);
	}
	uint32_t glsl(B::Glsl function, uint32_t n, const Words &operands)
	{
		return b_.glsl(function, b_.floats(n), operands);
	}

	// Registers. Within a block they are values; between blocks, variables.

	Lane read(uint32_t gpr, uint32_t channel)
	{
		if (!first_ && !(flow_[block_].writes[gpr] >> channel & 1))
			flow_[block_].reads[gpr] |= 1 << channel;
		if (!blocks_ && !(known_[gpr] >> channel & 1)) {
			now_[gpr][channel] = constant_lane(0);
			known_[gpr] |= 1 << channel;
		}
		if (!(known_[gpr] >> channel & 1)) {
			loaded_.in[gpr] = true;
			const Lanes lanes = split(b_.fresh(B::Load, b_.floats(4), { variable(gpr) }), 4);
			for (uint32_t at = 0; at < 4; at++)
				if (!(known_[gpr] >> at & 1))
					now_[gpr][at] = lanes[at];
			known_[gpr] = 0xF;
		}
		return now_[gpr][channel];
	}

	void write(uint32_t gpr, uint32_t channel, const Lane &lane)
	{
		now_[gpr][channel] = lane;
		known_[gpr] |= 1 << channel;
		dirty_[gpr] |= 1 << channel;
		if (!first_)
			flow_[block_].writes[gpr] |= 1 << channel;
	}

	// Makes one vector of a register's four floats, as xsc gives every value a register of its own.
	void pack(uint32_t gpr)
	{
		Lanes lanes(4, constant_lane(0));
		for (uint32_t channel = 0; channel < 4; channel++)
			if (known_[gpr] >> channel & 1)
				lanes[channel] = now_[gpr][channel];
		const Lanes packed = split(vector(lanes), 4);
		for (uint32_t channel = 0; channel < 4; channel++)
			if (!lanes[channel].constant)
				now_[gpr][channel] = packed[channel];
	}

	uint32_t variable(uint32_t gpr)
	{
		if (!variables_[gpr])
			variables_[gpr] = b_.local(b_.floats(4));
		return variables_[gpr];
	}

	void spill()
	{
		for (uint32_t gpr = 0; gpr < kRegisters; gpr++) {
			const uint8_t live = first_ ? flow_[block_].live[gpr] : 0;
			if (dirty_[gpr] & live) {
				Lanes lanes(4, constant_lane(0));
				for (uint32_t channel = 0; channel < 4; channel++)
					if (live >> channel & 1)
						lanes[channel] = read(gpr, channel);
				// What isn't read is whatever keeps the vector as it is.
				const auto vector_lane = std::find_if(lanes.begin(), lanes.end(),
					[](const Lane &lane) { return !lane.constant && lane.width == 4; });
				if (vector_lane != lanes.end())
					for (uint32_t channel = 0; channel < 4; channel++)
						if (!(live >> channel & 1)) {
							lanes[channel] = *vector_lane;
							lanes[channel].component = (uint8_t)channel;
						}
				b_.statement(B::Store, { variable(gpr), vector(lanes) });
			}
			dirty_[gpr] = known_[gpr] = 0;
		}
	}

	void enter(uint32_t label)
	{
		block_++;
		if (!first_) {
			flow_.push_back({});
			flow_.back().label = label;
		}
	}

	void start_block(uint32_t label)
	{
		b_.label(label);
		enter(label);
		known_.fill(0);
		for (Lane &lane : previous_)
			lane = constant_lane(0);
	}

	void jump(uint32_t label)
	{
		b_.statement(B::Branch, { label });
		if (!first_)
			flow_[block_].next.push_back(label);
	}

	void fork(uint32_t condition, uint32_t yes, uint32_t no)
	{
		b_.statement(B::BranchConditional, { condition, yes, no });
		if (!first_)
			flow_[block_].next = { yes, no };
	}

	// Constants.

	// The slot of a constant, or in the pass that collects them, 0.
	uint32_t slot(uint8_t kind, uint8_t bank, uint32_t index)
	{
		if (!first_) {
			for (const LatteConstantRange &range : out_.constants)
				if (range.kind == kind && range.bank == bank && index >= range.index && index < range.index + range.count)
					return 0;
			out_.constants.push_back({ kind, bank, (uint16_t)index, 1, 0 });
			return 0;
		}
		for (const LatteConstantRange &range : out_.constants)
			if (range.kind == kind && range.bank == bank && index >= range.index && index < range.index + range.count)
				return range.slot + index - range.index;
		throw Refusal{ "a constant the first pass didn't see" };
	}

	void declare_constants()
	{
		if (!out_.constant_count)
			out_.constant_count = 1;
		const uint32_t array =
			b_.type(B::TypeArray, { b_.floats(4), b_.constant_int((int32_t)out_.constant_count) });
		b_.decorate({ array, 6, 16 });
		const uint32_t block = b_.type(B::TypeStruct, { array });
		b_.decorate({ block, 2 });
		b_.decorate_member({ block, 0, 35, 0 });
		block_variable_ = b_.global(B::Uniform, block);
		b_.decorate({ block_variable_, 34, 0 });
		b_.decorate({ block_variable_, 33, LATTE_TEXTURE_UNITS });
	}

	Lane constant(uint8_t kind, uint8_t bank, uint32_t index, uint32_t channel)
	{
		const uint32_t at = b_.constant_int((int32_t)slot(kind, bank, index));
		const uint32_t type = b_.pointer(B::Uniform, b_.floats(4));
		const uint32_t pointer = b_.value(B::AccessChain, type, { block_variable_, b_.constant_int(0), at });
		return split(b_.value(B::Load, b_.floats(4), { pointer }), 4)[channel];
	}

	// The constant at first plus an index held as a float.
	uint32_t indexed_constant(uint8_t kind, uint8_t bank, uint32_t first, const Lane &index)
	{
		uint32_t limit = 256;
		if (kind == LATTE_CONSTANT_BLOCK) {
			out_.indexed_blocks |= 1u << bank;
			limit = key_.block_sizes[bank] ? key_.block_sizes[bank] : first + 1;
		}
		if (!first_) {
			limit = std::max(limit, first + 1);
			out_.constants.push_back({ kind, bank, (uint16_t)first, (uint16_t)(limit - first), 0 });
		}
		const int32_t base = (int32_t)slot(kind, bank, first);
		uint32_t at = b_.value(B::ConvertFToS, b_.int_type(), { scalar(index) });
		if (base)
			at = b_.value(B::IAdd, b_.int_type(), { at, b_.constant_int(base) });
		const uint32_t type = b_.pointer(B::Uniform, b_.floats(4));
		return b_.value(B::Load, b_.floats(4),
			{ b_.value(B::AccessChain, type, { block_variable_, b_.constant_int(0), at }) });
	}

	// Inputs and outputs.

	uint32_t semantic(uint32_t first_register, uint32_t index) const
	{
		return header_[first_register + index / 4] >> (index % 4 * 8) & 0xFF;
	}

	void load_inputs()
	{
		if (!key_.pixel) {
			const uint32_t count = std::min<uint32_t>(header_[16], 32);
			for (uint32_t index = 0; index < count; index++) {
				const uint32_t input = b_.global(B::Input, b_.floats(4));
				b_.decorate({ input, 30, index });
				out_.inputs.push_back((uint8_t)header_[17 + index]);
				set_register(index + 1, input);
			}
			return;
		}
		const uint32_t count = std::min<uint32_t>(header_[2] & 0x3F, 32);
		for (uint32_t index = 0; index < count; index++) {
			const uint32_t location = header_[5 + index] & 0xFF;
			if (location >= 16)
				continue;
			if (out_.interpolators >> location & 1)
				throw Refusal{ "two inputs of one semantic" };
			const uint32_t input = b_.global(B::Input, b_.floats(4));
			b_.decorate({ input, 30, location });
			out_.interpolators |= 1u << location;
			set_register(index, input);
		}
	}

	void set_register(uint32_t gpr, uint32_t input)
	{
		const Lanes lanes = split(b_.fresh(B::Load, b_.floats(4), { input }), 4);
		for (uint32_t channel = 0; channel < 4; channel++)
			write(gpr, channel, lanes[channel]);
	}

	uint32_t whole(uint32_t gpr)
	{
		Lanes lanes;
		for (uint32_t channel = 0; channel < 4; channel++)
			lanes.push_back(read(gpr, channel));
		return vector(lanes);
	}

	void output(uint32_t location, uint32_t value)
	{
		const uint32_t variable = b_.global(B::Output, b_.floats(4));
		b_.decorate({ variable, 30, location });
		b_.statement(B::Store, { variable, value });
	}

	void write_outputs()
	{
		if (key_.pixel) {
			if ((out_.color_outputs & 1) && key_.alpha_function != LATTE_ALPHA_ALWAYS)
				alpha_test();
			if (has_kill_) {
				out_.kills = true;
				const uint32_t gone = compare(B::FOrdGreaterThan, 1, { scalar(read(kKill, 0)), b_.constant(0) });
				spill();
				// From here a register's value is in its variable, also in a shader that had no blocks of its own.
				blocks_ = true;
				const uint32_t dead = b_.id(), alive = b_.id();
				b_.statement(B::SelectionMerge, { alive, 0 });
				fork(gone, dead, alive);
				start_block(dead);
				b_.statement(B::Kill, {});
				start_block(alive);
			}
			if (!out_.color_outputs)
				out_.color_outputs = 1;
			for (uint32_t color = 0; color < kColorTargets; color++)
				if (out_.color_outputs >> color & 1)
					output(color, whole(kColors + color));
			if (out_.writes_depth) {
				const uint32_t depth = b_.global(B::Output, b_.float_type());
				b_.decorate({ depth, 11, 22 });
				b_.statement(B::Store, { depth, scalar(read(kDepth, 0)) });
			}
			return;
		}
		// z becomes the 0 to w Xenos clips to.
		const uint32_t z = b_.value(B::FAdd, b_.float_type(),
			{ binary(B::FMul, 1, { scalar(read(kPosition, 2)), scalar(constant(LATTE_CONSTANT_DEPTH_RANGE, 0, 0, 0)) }),
				binary(B::FMul, 1, { scalar(read(kPosition, 3)), scalar(constant(LATTE_CONSTANT_DEPTH_RANGE, 0, 0, 1)) }) });
		write(kPosition, 2, split(z, 1)[0]);
		const uint32_t position = b_.global(B::Output, b_.floats(4));
		b_.decorate({ position, 11, 0 });
		b_.statement(B::Store, { position, whole(kPosition) });
		for (uint32_t location = 0; location < 16; location++) {
			if (out_.interpolators >> location & 1)
				output(location, whole(kParams + location));
			else if (key_.interpolators >> location & 1) {
				output(location, zero4());
				out_.interpolators |= 1u << location;
			}
		}
	}

	void kill_if(uint32_t condition)
	{
		has_kill_ = true;
		const uint32_t one = select(1, { condition, b_.constant(1), b_.constant(0) });
		const Lane before = known_[kKill] || !frames_.empty() || blocks_ ? read(kKill, 0) : constant_lane(0);
		const uint32_t both = before.constant && before.value == 0 ? one : glsl(B::FMax, 1, { scalar(before), one });
		write(kKill, 0, split(both, 1)[0]);
	}

	void alpha_test()
	{
		if (key_.alpha_function == 0) {
			has_kill_ = true;
			write(kKill, 0, constant_lane(1));
			return;
		}
		// The comparison that discards is the opposite of the test's.
		static const B::Op opposite[8] = { B::FOrdEqual, B::FOrdGreaterThanEqual, B::FUnordNotEqual, B::FOrdGreaterThan,
			B::FOrdLessThanEqual, B::FOrdEqual, B::FOrdLessThan, B::FOrdEqual };
		kill_if(compare(opposite[key_.alpha_function & 7], 1, { scalar(read(kColors, 3)),
			scalar(constant(LATTE_CONSTANT_ALPHA_REFERENCE, 0, 0, 0)) }));
	}

	// Control flow.

	bool blocks_ = false;

	void open_if(uint32_t condition)
	{
		if (frames_.empty() || frames_.back().loop || frames_.back().merge)
			throw Refusal{ "a predicate outside a push" };
		Frame &frame = frames_.back();
		frame.merge = b_.id();
		frame.else_label = b_.id();
		spill();
		blocks_ = true;
		const uint32_t then = b_.id();
		b_.statement(B::SelectionMerge, { frame.merge, 0 });
		fork(condition, then, frame.else_label);
		start_block(then);
	}

	void open_known_if(bool taken)
	{
		if (frames_.empty() || frames_.back().loop || frames_.back().merge)
			throw Refusal{ "a predicate outside a push" };
		frames_.back().always = taken;
		frames_.back().never = !taken;
		if (!taken)
			skipping_ = frames_.size();
	}

	void do_else()
	{
		if (skipping_ && frames_.size() > skipping_)
			return;
		if (!frames_.empty() && (frames_.back().always || frames_.back().never)) {
			skipping_ = frames_.back().always ? frames_.size() : 0;
			return;
		}
		if (frames_.empty() || frames_.back().loop || !frames_.back().else_label)
			throw Refusal{ "an else without an if" };
		Frame &frame = frames_.back();
		spill();
		jump(frame.merge);
		start_block(frame.else_label);
		frame.else_label = 0;
	}

	void pop(uint32_t count)
	{
		while (count--) {
			if (frames_.empty() || frames_.back().loop)
				throw Refusal{ "a pop without a push" };
			if (skipping_ == frames_.size())
				skipping_ = 0;
			const Frame frame = frames_.back();
			frames_.pop_back();
			if (!frame.merge)
				continue;
			spill();
			jump(frame.merge);
			if (frame.else_label) {
				start_block(frame.else_label);
				jump(frame.merge);
			}
			start_block(frame.merge);
		}
	}

	void open_loop()
	{
		Frame frame;
		if (skipping_) {
			frame.loop = true;
			frames_.push_back(frame);
			return;
		}
		frame.loop = frame.untested = true;
		frame.header = b_.id();
		frame.merge = b_.id();
		frame.continue_label = b_.id();
		frames_.push_back(frame);
		out_.loops = true;
		spill();
		blocks_ = true;
		const uint32_t body = b_.id();
		jump(frame.header);
		start_block(frame.header);
		b_.statement(B::LoopMerge, { frame.merge, frame.continue_label, 0 });
		jump(body);
		start_block(body);
	}

	void break_if(uint32_t condition)
	{
		const auto loop = std::find_if(frames_.rbegin(), frames_.rend(), [](const Frame &frame) { return frame.loop; });
		if (loop == frames_.rend())
			throw Refusal{ "a break outside a loop" };
		spill();
		if (frames_.back().untested) {
			frames_.back().untested = false;
			const uint32_t stay = b_.id();
			fork(condition, frames_.back().merge, stay);
			start_block(stay);
			return;
		}
		const uint32_t leave = b_.id(), stay = b_.id();
		b_.statement(B::SelectionMerge, { stay, 0 });
		fork(condition, leave, stay);
		start_block(leave);
		jump(loop->merge);
		start_block(stay);
	}

	void close_loop()
	{
		if (frames_.empty() || !frames_.back().loop)
			throw Refusal{ "a loop end without a loop" };
		const Frame frame = frames_.back();
		frames_.pop_back();
		if (skipping_)
			return;
		spill();
		jump(frame.continue_label);
		start_block(frame.continue_label);
		jump(frame.header);
		start_block(frame.merge);
	}

	void control_flow()
	{
		for (uint32_t pc = 0;; pc++) {
			const uint32_t low = word(pc * 2), high = word(pc * 2 + 1);
			if (high >> 29 & 1) {
				alu_clause(low, high);
				continue;
			}
			const uint32_t opcode = high >> 23 & 0x7F, pops = high & 7;
			switch (opcode) {
			case 0x00: // NOP
			case 0x0A: // JUMP: the ifs already skip what it does
			case 0x13: // CALL_FS: the vertex fetches
			case 0x14: // RETURN
				break;
			case 0x01:
				if (skipping_)
					break;
				texture_clause(low, (high >> 10 & 7) + (high >> 19 & 1) * 8 + 1);
				break;
			case 0x05:
				close_loop();
				break;
			case 0x06:
			case 0x07:
				open_loop();
				break;
			case 0x0D: // Its pops are the jump's, taken where no pixel is left.
				do_else();
				break;
			case 0x0E:
				pop(pops);
				break;
			case 0x27:
			case 0x28:
				if (skipping_)
					break;
				export_registers(low, high);
				break;
			default:
				refuse("control flow opcode", opcode);
			}
			if (high >> 21 & 1)
				break;
		}
	}

	void export_registers(uint32_t low, uint32_t high)
	{
		const uint32_t base = low & 0x1FFF, type = low >> 13 & 3, gpr = low >> 15 & 0x7F, burst = high >> 17 & 0xF;
		for (uint32_t index = 0; index <= burst; index++) {
			Lanes lanes;
			for (uint32_t channel = 0; channel < 4; channel++) {
				const uint32_t pick = high >> (3 * channel) & 7;
				lanes.push_back(pick < 4 ? read(gpr + index, pick) : constant_lane(pick == 5 ? 1.0f : 0.0f));
			}
			uint32_t to;
			if (key_.pixel && type == 0 && base == 61) {
				to = kDepth;
				out_.writes_depth = true;
			} else if (key_.pixel && type == 0 && base + index < 8) {
				if (base + index >= kColorTargets)
					continue;
				to = kColors + base + index;
				out_.color_outputs |= 1u << (base + index);
			} else if (!key_.pixel && type == 1 && base == 60) {
				to = kPosition;
			} else if (!key_.pixel && type == 1) {
				continue;
			} else if (!key_.pixel && type == 2 && base + index < 32) {
				const uint32_t location = semantic(4, base + index);
				if (location >= 16)
					continue;
				to = kParams + location;
				out_.interpolators |= 1u << location;
			} else {
				refuse("export", low & 0x7FFF);
			}
			for (uint32_t channel = 0; channel < 4; channel++)
				write(to, channel, lanes[channel]);
		}
	}

	// ALU.

	void alu_clause(uint32_t low, uint32_t high)
	{
		const uint32_t type = high >> 26 & 0xF, count = (high >> 18 & 0x7F) + 1;
		Clause clause;
		clause.bank[0] = low >> 22 & 0xF;
		clause.bank[1] = low >> 26 & 0xF;
		clause.base[0] = (high >> 2 & 0xFF) * 16;
		clause.base[1] = (high >> 10 & 0xFF) * 16;
		if (type == 9)
			frames_.push_back({});
		else if (type != 8 && type != 10 && type != 11 && type != 14 && type != 15)
			refuse("ALU clause", type);
		uint32_t at = (low & 0x3FFFFF) * 2;
		const uint32_t end = at + count * 2;
		while (at < end && !skipping_)
			alu_group(at, end, clause, type);
		if (type == 10 || type == 11)
			pop(type - 9);
		else if (type == 15)
			do_else();
	}

	static bool transcendental(uint32_t opcode)
	{
		return (opcode >= 0x61 && opcode <= 0x6F) || opcode == 0x73 || opcode == 0x75 || opcode == 0x79;
	}

	void alu_group(uint32_t &at, uint32_t end, const Clause &clause, uint32_t clause_type)
	{
		std::vector<AluInstruction> group;
		uint32_t used = 0, literals = 0;
		bool last = false;
		while (!last) {
			if (at >= end || group.size() == 5)
				throw Refusal{ "an ALU group without an end" };
			const uint32_t low = word(at), high = word(at + 1);
			at += 2;
			last = low >> 31;
			AluInstruction in{};
			in.three = (high >> 13 & 0x1F) >= 8;
			in.opcode = in.three ? high >> 13 & 0x1F : high >> 7 & 0x7FF;
			in.index_mode = low >> 26 & 7;
			in.predicate_select = low >> 29 & 3;
			in.gpr = high >> 21 & 0x7F;
			in.channel = high >> 29 & 3;
			in.clamp = high >> 31;
			in.sources[0] = { low & 0x1FF, low >> 10 & 3, (bool)(low >> 9 & 1), (bool)(low >> 12 & 1), false };
			in.sources[1] = { low >> 13 & 0x1FF, low >> 23 & 3, (bool)(low >> 22 & 1), (bool)(low >> 25 & 1), false };
			in.source_count = 2;
			in.write = true;
			if (high >> 28 & 1)
				throw Refusal{ "a relative destination" };
			if (in.three) {
				in.sources[2] = { high & 0x1FF, high >> 10 & 3, (bool)(high >> 9 & 1), (bool)(high >> 12 & 1), false };
				in.source_count = 3;
			} else {
				in.sources[0].absolute = high & 1;
				in.sources[1].absolute = high >> 1 & 1;
				in.updates_mask = high >> 2 & 1;
				in.updates_predicate = high >> 3 & 1;
				in.write = high >> 4 & 1;
				in.omod = high >> 5 & 3;
			}
			for (uint32_t source = 0; source < in.source_count; source++)
				if (in.sources[source].select == 253)
					literals = std::max(literals, in.sources[source].channel + 1);
			in.unit = !in.three && transcendental(in.opcode) ? 4 : in.channel;
			if (used >> in.unit & 1)
				in.unit = 4;
			used |= 1u << in.unit;
			group.push_back(in);
		}
		uint32_t literal[4] = {};
		for (uint32_t index = 0; index < literals; index++)
			literal[index] = word(at + index);
		at += (literals + 1) / 2 * 2;

		// What the group reads is what was there before it.
		std::vector<std::array<Lane, 3>> sources(group.size());
		for (size_t index = 0; index < group.size(); index++)
			for (uint32_t source = 0; source < group[index].source_count; source++)
				sources[index][source] = read_source(group[index], group[index].sources[source], clause, literal);

		std::vector<Lane> results(group.size(), constant_lane(0));
		std::vector<bool> done(group.size());
		uint32_t condition = 0;
		// The condition where it is known: 0 or 1.
		int outcome = -1;
		const AluInstruction *predicate = nullptr;
		std::vector<std::pair<uint32_t, Lane>> address;
		for (size_t index = 0; index < group.size(); index++) {
			if (done[index])
				continue;
			const AluInstruction &in = group[index];
			if (!in.three && (in.opcode == 0x50 || in.opcode == 0x51 || in.opcode == 0x52)) {
				reduction(group, sources, results, done, in.opcode == 0x52);
				continue;
			}
			done[index] = true;
			if (!in.three && in.opcode == 0x1A)
				continue;
			if (!in.three && is_predicate(in.opcode)) {
				const Lane &left = sources[index][0], &right = sources[index][1];
				if (left.constant && right.constant)
					outcome = compare_values((in.opcode >= 0x42 ? in.opcode - 0x42 : in.opcode) & 3, left.value, right.value);
				else if (in.updates_mask)
					note_branch(common_uniform(sources[index], 2));
				condition = compared(in.opcode, { scalar(sources[index][0]), scalar(sources[index][1]) });
				predicate = &in;
				continue;
			}
			if (!in.three && is_kill(in.opcode)) {
				if (!key_.pixel)
					throw Refusal{ "a vertex shader that discards" };
				kill_if(compared(in.opcode, { scalar(sources[index][0]), scalar(sources[index][1]) }));
				continue;
			}
			if (!in.three && (in.opcode == 0x16 || in.opcode == 0x18)) {
				const uint32_t value = scalar(sources[index][0]);
				address.push_back(
					{ in.channel, split(in.opcode == 0x16 ? glsl(B::Floor, 1, { value }) : value, 1)[0] });
				continue;
			}
			if (fold(in, sources[index], results[index]))
				continue;
			// The same operation in other lanes is done at once.
			std::vector<size_t> alike{ index };
			for (size_t other = index + 1; other < group.size() && alike.size() < 4; other++)
				if (!done[other] && !foldable(group[other], sources[other]) && group[other].three == in.three && group[other].opcode == in.opcode &&
					group[other].omod == in.omod && group[other].clamp == in.clamp) {
					alike.push_back(other);
					done[other] = true;
				}
			std::sort(alike.begin(), alike.end(),
				[&](size_t left, size_t right) { return group[left].channel < group[right].channel; });
			std::array<Lanes, 3> operands;
			for (const size_t lane : alike)
				for (uint32_t source = 0; source < in.source_count; source++)
					operands[source].push_back(sources[lane][source]);
			const Lanes values = modified(operation(in, operands), in);
			for (size_t lane = 0; lane < alike.size(); lane++)
				results[alike[lane]] = values[lane];
		}

		for (size_t index = 0; index < group.size(); index++) {
			const AluInstruction &in = group[index];
			if (!results[index].constant)
				results[index].uniform = common_uniform(sources[index], in.source_count);
			previous_[in.unit] = results[index];
			if (!in.write || (!in.three && is_effect(in.opcode)))
				continue;
			Lane value = results[index];
			if (in.predicate_select) {
				if (in.predicate_select == 1)
					refuse("predicate select", in.predicate_select);
				const uint32_t set = compare(B::FOrdGreaterThan, 1, { scalar(read(kPredicate, 0)), b_.constant(0) });
				const uint32_t yes = scalar(value), no = scalar(read(in.gpr, in.channel));
				value = split(in.predicate_select == 3 ? select(1, { set, yes, no }) : select(1, { set, no, yes }), 1)[0];
			}
			write(in.gpr, in.channel, value);
		}
		for (const auto &[channel, value] : address)
			write(kAddress, channel, value);
		if (key_.pack)
			for (const AluInstruction &in : group)
				if (in.write && in.gpr < kAddress)
					pack(in.gpr);
		if (!predicate)
			return;
		if (predicate->updates_predicate && !predicate->updates_mask)
			write(kPredicate, 0,
				outcome >= 0 ? constant_lane((float)outcome)
							 : split(select(1, { condition, b_.constant(1), b_.constant(0) }), 1)[0]);
		if (predicate->write)
			throw Refusal{ "a predicate that writes a register" };
		if (!predicate->updates_mask)
			return;
		if (clause_type == 14)
			break_if(condition);
		else if (outcome >= 0)
			open_known_if(outcome);
		else
			open_if(condition);
	}

	// Comparisons come in fours: equal, greater, greater or equal, not equal.
	static bool compare_values(uint32_t which, float left, float right)
	{
		return which == 0 ? left == right : which == 1 ? left > right : which == 2 ? left >= right : left != right;
	}

	static bool is_conditional_move(const AluInstruction &in)
	{
		return in.three && in.opcode >= 0x18 && in.opcode <= 0x1E && in.opcode != 0x1B;
	}

	static bool foldable(const AluInstruction &in, const std::array<Lane, 3> &sources)
	{
		if (in.omod || in.clamp || !sources[0].constant)
			return false;
		if (in.three)
			return is_conditional_move(in);
		const bool compares = (in.opcode >= 0x08 && in.opcode <= 0x0F) || (in.opcode >= 0x3A && in.opcode <= 0x3D);
		return in.opcode == 0x19 || (compares && sources[1].constant);
	}

	// What needs no instruction: moves, comparisons of known numbers, and choices by one.
	static bool fold(const AluInstruction &in, const std::array<Lane, 3> &sources, Lane &result)
	{
		if (!foldable(in, sources))
			return false;
		if (in.three) {
			result = sources[compare_values((in.opcode - 0x18) & 3, sources[0].value, 0) ? 1 : 2];
		} else if (in.opcode == 0x19) {
			result = sources[0];
		} else {
			const uint32_t which = in.opcode >= 0x3A ? in.opcode - 0x3A : in.opcode & 3;
			const bool holds = compare_values(which, sources[0].value, sources[1].value);
			result = constant_lane(!holds ? 0.0f : in.opcode < 0x0C ? 1.0f : -1.0f);
			if (holds && in.opcode >= 0x0C)
				result.bits = 0xFFFFFFFF;
		}
		return true;
	}

	// The one constant that these, but for known numbers, were all worked out from, or -1.
	static int common_uniform(const std::array<Lane, 3> &sources, uint32_t count)
	{
		int uniform = -1;
		for (uint32_t source = 0; source < count; source++) {
			if (sources[source].constant)
				continue;
			if (sources[source].uniform < 0 || (uniform >= 0 && uniform != sources[source].uniform))
				return -1;
			uniform = sources[source].uniform;
		}
		return uniform;
	}

	void note_branch(int uniform)
	{
		if (uniform < 0)
			return;
		std::vector<LatteFixedConstant> &all = out_.branch_constants;
		if (std::find(all.begin(), all.end(), uniforms_[uniform]) == all.end())
			all.push_back(uniforms_[uniform]);
	}

	Lane uniform_lane(uint8_t kind, uint8_t bank, uint32_t index, uint32_t channel)
	{
		LatteFixedConstant place = { kind, bank, (uint16_t)index, (uint8_t)channel, 0 };
		for (const LatteFixedConstant &fixed : key_.fixed) {
			place.bits = fixed.bits;
			if (fixed == place)
				return literal_lane(fixed.bits);
		}
		place.bits = 0;
		Lane lane = constant(kind, bank, index, channel);
		lane.uniform = (int)(std::find(uniforms_.begin(), uniforms_.end(), place) - uniforms_.begin());
		if (lane.uniform == (int)uniforms_.size())
			uniforms_.push_back(place);
		lane.bits_of = lane.uniform;
		lane.bit_width = 32;
		return lane;
	}

	// A lane of the bits `what` tells of: known if there are none, from the CPU if a float holds them, else `otherwise`.
	Lane bit_field(const Lane &what, const Lane &otherwise)
	{
		if (!what.bit_width)
			return constant_lane(0);
		Lane lane = otherwise;
		if (what.bit_width <= 24) {
			const LatteFixedConstant &from = uniforms_[what.bits_of];
			const LatteBitField field = { from.kind, from.bank, from.index, from.channel, what.low, what.bit_width, what.up,
				what.is_signed };
			std::vector<LatteBitField> &all = out_.bit_fields;
			const size_t at = std::find(all.begin(), all.end(), field) - all.begin();
			if (at == all.size() && first_)
				return otherwise;
			if (at == all.size())
				all.push_back(field);
			lane = constant(LATTE_CONSTANT_BIT_FIELDS, 0, (uint32_t)at / 4, (uint32_t)at % 4);
			out_.integers = true;
		}
		lane.bits_of = what.bits_of;
		lane.low = what.low;
		lane.bit_width = what.bit_width;
		lane.up = what.up;
		lane.is_signed = what.is_signed;
		return lane;
	}

	static bool is_predicate(uint32_t opcode) { return (opcode >= 0x20 && opcode <= 0x23) || (opcode >= 0x42 && opcode <= 0x45); }
	static bool is_kill(uint32_t opcode) { return (opcode >= 0x2C && opcode <= 0x2F) || (opcode >= 0x46 && opcode <= 0x49); }
	static bool is_effect(uint32_t opcode)
	{
		return is_predicate(opcode) || is_kill(opcode) || opcode == 0x16 || opcode == 0x18 || opcode == 0x1A;
	}

	// Predicates and kills come in fours: equal, greater, greater or equal, not equal.
	uint32_t compared(uint32_t opcode, const Words &sides)
	{
		static const B::Op order[4] = { B::FOrdEqual, B::FOrdGreaterThan, B::FOrdGreaterThanEqual, B::FUnordNotEqual };
		uint32_t which = opcode & 3;
		if (opcode >= 0x42) {
			out_.integers = true;
			which = (opcode - 0x42) & 3;
		}
		return compare(order[which], 1, sides);
	}

	Lane read_source(const AluInstruction &in, const Source &source, const Clause &clause, const uint32_t literal[4])
	{
		Lane lane;
		const uint32_t select = source.select;
		if (source.relative && (select < 128 || in.index_mode > 3))
			refuse("a relative source", select);
		if (select < 128) {
			lane = read(select, source.channel);
		} else if (select < 192 || select >= 256) {
			const bool block = select < 192;
			const uint32_t half = block ? (select - 128) >> 5 : 0;
			const uint32_t index = block ? clause.base[half] + (select & 31) : select - 256;
			const uint8_t kind = block ? LATTE_CONSTANT_BLOCK : LATTE_CONSTANT_REGISTER;
			const uint8_t bank = (uint8_t)(block ? clause.bank[half] : 0);
			lane = source.relative
				? split(indexed_constant(kind, bank, index, read(kAddress, in.index_mode)), 4)[source.channel]
				: uniform_lane(kind, bank, index, source.channel);
		} else if (select == 248) {
			lane = constant_lane(0);
		} else if (select == 249 || select == 250) {
			lane = constant_lane(1);
			lane.bits = select == 250 ? 1 : lane.bits;
		} else if (select == 251) {
			lane = constant_lane(-1);
			lane.bits = 0xFFFFFFFF;
		} else if (select == 252) {
			lane = constant_lane(0.5f);
		} else if (select == 253) {
			lane = literal_lane(literal[source.channel]);
		} else if (select == 254) {
			lane = previous_[source.channel];
		} else if (select == 255) {
			lane = previous_[4];
		} else {
			refuse("source", select);
		}
		if (source.absolute) {
			if (lane.constant)
				lane = constant_lane(std::fabs(lane.value));
			else
				lane = modified_source(lane, true);
		}
		if (source.negate) {
			if (lane.constant)
				lane = constant_lane(-lane.value);
			else
				lane = modified_source(lane, false);
		}
		return lane;
	}

	// On the whole vector, so lanes modified alike stay one vector.
	Lane modified_source(const Lane &lane, bool absolute)
	{
		const uint32_t type = b_.floats(lane.width);
		Lane result = lane;
		result.id = absolute ? b_.glsl(B::FAbs, type, { lane.id }) : b_.value(B::FNegate, type, { lane.id });
		return result;
	}

	Lanes modified(Lanes lanes, const AluInstruction &in)
	{
		const uint32_t n = (uint32_t)lanes.size();
		if (in.omod) {
			static const float scale[4] = { 1, 2, 4, 0.5f };
			lanes = split(binary(B::FMul, n, { vector(lanes), fill(n, scale[in.omod]) }), n);
		}
		if (in.clamp)
			lanes = split(glsl(B::FClamp, n, { vector(lanes), fill(n, 0), fill(n, 1) }), n);
		return lanes;
	}

	void reduction(const std::vector<AluInstruction> &group, const std::vector<std::array<Lane, 3>> &sources,
		std::vector<Lane> &results, std::vector<bool> &done, bool cube)
	{
		Lanes left(4, constant_lane(0)), right(4, constant_lane(0));
		std::vector<size_t> members;
		for (size_t index = 0; index < group.size(); index++) {
			const AluInstruction &in = group[index];
			if (in.three || in.unit == 4 || (cube ? in.opcode != 0x52 : in.opcode != 0x50 && in.opcode != 0x51))
				continue;
			left[in.unit] = sources[index][0];
			right[in.unit] = sources[index][1];
			members.push_back(index);
			done[index] = true;
		}
		if (members.size() != 4)
			throw Refusal{ "a reduction without its four lanes" };
		if (cube) {
			// The direction itself, laid out so that what follows, x / |z| + 1.5 and y / |z| + 1.5 and w for the
			// face, gives it back to the sample.
			const Lane lanes[4] = { right[0], right[1], constant_lane(1), left[0] };
			for (const size_t index : members)
				results[index] = lanes[group[index].unit];
			return;
		}
		const auto is_zero = [](const Lane &lane) { return lane.constant && lane.value == 0; };
		uint32_t n = 4;
		while (n > 2 && (is_zero(left[n - 1]) || is_zero(right[n - 1])))
			n--;
		left.resize(n);
		right.resize(n);
		const Lanes value =
			split(b_.value(B::Dot, b_.float_type(), { vector(left), vector(right) }), 1);
		for (const size_t index : members)
			results[index] = modified(value, group[index])[0];
	}

	Lanes operation(const AluInstruction &in, const std::array<Lanes, 3> &operands)
	{
		const uint32_t n = (uint32_t)operands[0].size();
		const auto a = [&] { return vector(operands[0]); };
		const auto b = [&] { return vector(operands[1]); };
		const auto c = [&] { return vector(operands[2]); };
		const auto chosen = [&](uint32_t condition, float yes) {
			return split(select(n, { condition, fill(n, yes), fill(n, 0) }), n);
		};
		if (in.three) {
			switch (in.opcode) {
			case 0x10:
			case 0x11:
			case 0x12:
			case 0x13:
			case 0x14: {
				const uint32_t sum = binary(B::FAdd, n, { binary(B::FMul, n, { a(), b() }), c() });
				const float scale = in.opcode == 0x11 ? 2 : in.opcode == 0x12 ? 4 : in.opcode == 0x13 ? 0.5f : 1;
				return split(scale == 1 ? sum : binary(B::FMul, n, { sum, fill(n, scale) }), n);
			}
			case 0x18:
			case 0x1C:
				return split(select(n, { compare(B::FOrdEqual, n, { a(), fill(n, 0) }), b(), c() }), n);
			case 0x19:
			case 0x1D:
				return split(select(n, { compare(B::FOrdGreaterThan, n, { a(), fill(n, 0) }), b(), c() }), n);
			case 0x1A:
			case 0x1E:
				return split(select(n, { compare(B::FOrdGreaterThanEqual, n, { a(), fill(n, 0) }), b(), c() }), n);
			default:
				refuse("three-operand opcode", in.opcode);
			}
		}
		switch (in.opcode) {
		case 0x34: case 0x35: case 0x36: case 0x37: case 0x38: case 0x39: case 0x3A: case 0x3B: case 0x3C: case 0x3D:
		case 0x3E: case 0x3F: case 0x6C: case 0x6D: case 0x70: case 0x71: case 0x72: case 0x73: case 0x75:
			out_.integers = true;
		}
		switch (in.opcode) {
		case 0x00:
		case 0x34:
			return split(binary(B::FAdd, n, { a(), b() }), n);
		case 0x35:
			return split(binary(B::FSub, n, { a(), b() }), n);
		case 0x01:
		case 0x02:
		case 0x73:
		case 0x75:
			return split(binary(B::FMul, n, { a(), b() }), n);
		case 0x03:
		case 0x05:
		case 0x36:
		case 0x38:
			return split(glsl(B::FMax, n, { a(), b() }), n);
		case 0x04:
		case 0x06:
		case 0x37:
		case 0x39:
			return split(glsl(B::FMin, n, { a(), b() }), n);
		case 0x08:
			return chosen(compare(B::FOrdEqual, n, { a(), b() }), 1);
		case 0x09:
			return chosen(compare(B::FOrdGreaterThan, n, { a(), b() }), 1);
		case 0x0A:
			return chosen(compare(B::FOrdGreaterThanEqual, n, { a(), b() }), 1);
		case 0x0B:
			return chosen(compare(B::FUnordNotEqual, n, { a(), b() }), 1);
		case 0x0C:
		case 0x3A:
			return chosen(compare(B::FOrdEqual, n, { a(), b() }), -1);
		case 0x0D:
		case 0x3B:
		case 0x3E:
			return chosen(compare(B::FOrdGreaterThan, n, { a(), b() }), -1);
		case 0x0E:
		case 0x3C:
		case 0x3F:
			return chosen(compare(B::FOrdGreaterThanEqual, n, { a(), b() }), -1);
		case 0x0F:
		case 0x3D:
			return chosen(compare(B::FUnordNotEqual, n, { a(), b() }), -1);
		case 0x10:
			return split(glsl(B::Fract, n, { a() }), n);
		case 0x11:
		case 0x6B:
		case 0x79:
			return split(glsl(B::Trunc, n, { a() }), n);
		case 0x13:
			return split(glsl(B::Floor, n, { binary(B::FAdd, n, { a(), fill(n, 0.5f) }) }), n);
		case 0x14:
			return split(glsl(B::Floor, n, { a() }), n);
		case 0x19:
		case 0x6C:
		case 0x6D:
			return operands[0];
		case 0x30:
			return each(operands, [&](const Lane &x, const Lane &y) { return bit_and(x, y); });
		case 0x31:
			return each(operands, [&](const Lane &x, const Lane &y) {
				if (x.constant && x.bits == 0)
					return y;
				if (y.constant && y.bits == 0)
					return x;
				return one(select(1, { compare(B::FOrdEqual, 1, { scalar(x), b_.constant(0) }), scalar(y), scalar(x) }));
			});
		case 0x33:
			return split(binary(B::FSub, n, { fill(n, -1), a() }), n);
		case 0x61:
			return split(glsl(B::Exp2, n, { a() }), n);
		case 0x62:
		case 0x63:
			return split(glsl(B::Log2, n, { a() }), n);
		case 0x64:
		case 0x65:
		case 0x66:
			return split(binary(B::FDiv, n, { fill(n, 1), a() }), n);
		case 0x67:
		case 0x68:
		case 0x69:
			return split(glsl(B::InverseSqrt, n, { a() }), n);
		case 0x6A:
			return split(glsl(B::Sqrt, n, { a() }), n);
		case 0x6E:
		case 0x6F: {
			// The angle is in turns, and Xenos's sine is good for half of one either way.
			const uint32_t turns = binary(B::FSub, n,
				{ glsl(B::Fract, n, { binary(B::FAdd, n, { a(), fill(n, 0.5f) }) }), fill(n, 0.5f) });
			const uint32_t angle = binary(B::FMul, n, { turns, fill(n, 6.2831853f) });
			return split(glsl(in.opcode == 0x6E ? B::Sin : B::Cos, n, { angle }), n);
		}
		case 0x70:
		case 0x71:
		case 0x72:
			return each(operands, [&](const Lane &x, const Lane &y) { return shift(x, y, in.opcode); });
		default:
			refuse("two-operand opcode", in.opcode);
		}
	}

	static Lane one(uint32_t id) { return split(id, 1)[0]; }

	template <typename Function> Lanes each(const std::array<Lanes, 3> &operands, Function function)
	{
		Lanes lanes;
		for (size_t lane = 0; lane < operands[0].size(); lane++)
			lanes.push_back(function(operands[0][lane], operands[1][lane]));
		return lanes;
	}

	// ASHR_INT, LSHR_INT and LSHL_INT: 0x70 to 0x72.
	Lane shift(const Lane &value, const Lane &by, uint32_t opcode)
	{
		const bool left = opcode == 0x72;
		if (by.constant && by.value >= 0 && by.value < 32) {
			const uint32_t count = (uint32_t)by.value;
			if (value.constant) {
				const uint32_t bits = left ? value.bits << count
					: opcode == 0x71	   ? value.bits >> count
										   : (uint32_t)((int32_t)value.bits >> count);
				Lane lane = constant_lane((float)(int32_t)bits);
				lane.bits = bits;
				return lane;
			}
			if (value.bits_of >= 0 && (opcode != 0x71 || !value.is_signed)) {
				Lane what = value;
				if (left) {
					what.up = (uint8_t)std::min(what.up + count, 32u);
					what.bit_width = std::min<uint8_t>(what.bit_width, 32 - what.up);
				} else {
					what.is_signed |= opcode == 0x70 && what.up + what.bit_width == 32;
					const uint32_t kept = std::min<uint32_t>(what.up, count), lost = count - kept;
					what.up -= kept;
					what.low += lost;
					what.bit_width -= std::min<uint32_t>(what.bit_width, lost);
				}
				// Past the sign there is only the sign.
				if (what.bit_width || !what.is_signed)
					return bit_field(what, shifted(value, by, left));
			}
		}
		return shifted(value, by, left);
	}

	Lane shifted(const Lane &value, const Lane &by, bool left)
	{
		uint32_t scale;
		if (by.constant)
			scale = b_.constant(std::exp2(left ? by.value : -by.value));
		else
			scale = glsl(B::Exp2, 1, { left ? scalar(by) : b_.value(B::FNegate, b_.float_type(), { scalar(by) }) });
		const uint32_t scaled = binary(B::FMul, 1, { scalar(value), scale });
		return one(left ? scaled : glsl(B::Floor, 1, { scaled }));
	}

	// The bits of x, itself bits of a constant, that a run of them leaves.
	Lane masked(const Lane &x, uint32_t run)
	{
		const uint32_t first = (uint32_t)std::countr_zero(run), end = 32 - (uint32_t)std::countl_zero(run);
		Lane what = x;
		const uint32_t from = std::max<uint32_t>(first, x.up), to = std::min<uint32_t>(end, x.up + x.bit_width);
		what.bit_width = to > from ? (uint8_t)(to - from) : 0;
		what.low = (uint8_t)(x.low + (from - x.up));
		what.up = (uint8_t)from;
		what.is_signed = false;
		return bit_field(what, x);
	}

	// One side is a mask, 0 or -1, or a constant run of bits.
	Lane bit_and(Lane x, Lane y)
	{
		if (x.constant && !y.constant)
			std::swap(x, y);
		if (x.constant) {
			uint32_t both = x.bits & y.bits;
			return literal_lane(both);
		}
		if (y.constant) {
			if (y.bits == 0)
				return y;
			if (y.bits == 0xFFFFFFFF)
				return x;
			if (y.bits == 0x7FFFFFFF)
				return one(glsl(B::FAbs, 1, { scalar(x) }));
			if ((y.bits >> 23 & 0xFF) == 0xFF)
				refuse("AND with bits", y.bits);
			if (x.bits_of >= 0 && !x.is_signed && !(y.bits & (y.bits - 1))) {
				// One bit, or the float with that one, for a flag.
				const Lane flag = masked(x, y.bits);
				if (!(y.bits >> 23) || flag.constant)
					return flag;
				return one(select(1, { compare(B::FOrdEqual, 1, { scalar(flag), b_.constant(0) }), b_.constant(0), scalar(y) }));
			}
			if (y.bits >> 23) // a float, or the high bits, which a mask picks whole
				return one(select(1, { compare(B::FOrdEqual, 1, { scalar(x), b_.constant(0) }), b_.constant(0), scalar(y) }));
			uint32_t low = 0;
			while (!(y.bits >> low & 1))
				low++;
			uint32_t high = low;
			while (y.bits >> high & 1)
				high++;
			if (y.bits >> high)
				refuse("AND with bits", y.bits);
			out_.integers = true;
			if (x.bits_of >= 0 && (!x.is_signed || (int)high <= x.up + x.bit_width)) {
				const Lane field = masked(x, y.bits);
				if (field.constant || field.bit_width <= 24)
					return field;
			}
			// value mod 2^high, less what is below 2^low.
			const auto below = [&](uint32_t bit) {
				const uint32_t part =
					glsl(B::Fract, 1, { binary(B::FMul, 1, { scalar(x), b_.constant(std::exp2(-(float)bit)) }) });
				return binary(B::FMul, 1, { part, b_.constant(std::exp2((float)bit)) });
			};
			return one(low ? binary(B::FSub, 1, { below(high), below(low) }) : below(high));
		}
		const uint32_t zero = b_.constant(0), a = scalar(x), b = scalar(y);
		const uint32_t picked = select(1, { compare(B::FOrdEqual, 1, { a, b_.constant(-1) }), b, a });
		return one(select(1, { compare(B::FOrdEqual, 1, { b, zero }), zero, picked }));
	}

	// Textures.

	uint32_t sampler(uint32_t unit, uint32_t dimension, bool shadow)
	{
		if (unit >= LATTE_TEXTURE_UNITS)
			refuse("texture unit", unit);
		if (!samplers_[unit]) {
			out_.textures |= 1u << unit;
			if (shadow)
				out_.shadow_textures |= 1u << unit;
			const uint32_t image = b_.type(B::TypeImage, { b_.float_type(), dimension, shadow, 0, 0, 1, 0 });
			sampler_types_[unit] = b_.type(B::TypeSampledImage, { image });
			samplers_[unit] = b_.global(B::UniformConstant, sampler_types_[unit]);
			b_.decorate({ samplers_[unit], 34, 0 });
			b_.decorate({ samplers_[unit], 33, unit });
		} else if ((out_.shadow_textures >> unit & 1) != shadow) {
			throw Refusal{ "a texture both compared and not" };
		}
		return b_.value(B::Load, sampler_types_[unit], { samplers_[unit] });
	}

	void texture_clause(uint32_t address, uint32_t count)
	{
		for (uint32_t index = 0; index < count; index++) {
			const uint32_t at = address * 2 + index * 4;
			fetch(word(at), word(at + 1), word(at + 2));
		}
	}

	void fetch(uint32_t w0, uint32_t w1, uint32_t w2)
	{
		const uint32_t opcode = w0 & 0x1F, unit = w0 >> 8 & 0xFF, from = w0 >> 16 & 0x7F, to = w1 & 0x7F;
		if ((w0 >> 23 & 1) || (w1 >> 7 & 1))
			throw Refusal{ "a relative fetch" };
		uint32_t picks[4];
		for (uint32_t channel = 0; channel < 4; channel++)
			picks[channel] = w1 >> (9 + 3 * channel) & 7;
		if (opcode == 0) {
			// A uniform block read at an index.
			if (unit < 0x80 || unit >= 0x80 + LATTE_UNIFORM_BLOCKS)
				refuse("a fetch from buffer", unit);
			out_.integers = true;
			const uint32_t value = indexed_constant(
				LATTE_CONSTANT_BLOCK, (uint8_t)(unit - 0x80), 0, read(from, w0 >> 24 & 3));
			store(to, picks, split(value, 4));
			return;
		}
		if (opcode == 0x0E) // The cube of an array of them; the game's are single.
			return;
		if (unit >= LATTE_TEXTURE_UNITS)
			refuse("texture unit", unit);
		Lanes coordinate;
		for (uint32_t channel = 0; channel < 4; channel++) {
			const uint32_t pick = w2 >> (20 + 3 * channel) & 7;
			coordinate.push_back(pick < 4 ? read(from, pick) : constant_lane(pick == 5 ? 1.0f : 0.0f));
		}
		const uint8_t dimension = key_.dimensions[unit];
		if (opcode == 0x04) {
			const Lane levels = constant(LATTE_CONSTANT_TEXTURE_SLICES, (uint8_t)unit, 0, 1);
			const Lane slices = constant(LATTE_CONSTANT_TEXTURE_SLICES, (uint8_t)unit, 0, 2);
			const bool deep = dimension == LATTE_TEXTURE_3D || dimension == LATTE_TEXTURE_ARRAY;
			store(to, picks,
				{ constant(LATTE_CONSTANT_TEXTURE_SIZE, (uint8_t)unit, 0, 0),
					constant(LATTE_CONSTANT_TEXTURE_SIZE, (uint8_t)unit, 0, 1), deep ? slices : constant_lane(0), levels });
			return;
		}
		const bool shadow = opcode >= 0x18 && opcode <= 0x1B;
		const Lane inverse[2] = { constant_if(opcode, w2, unit, 2), constant_if(opcode, w2, unit, 3) };
		// Offsets are in half texels.
		for (uint32_t axis = 0; axis < 2; axis++) {
			const int32_t offset = (int32_t)(w2 << (27 - 5 * axis)) >> 27;
			if (opcode == 0x03 || (opcode == 0x10 && !(w1 >> 28 & 3)))
				coordinate[axis] = one(binary(B::FMul, 1,
					{ binary(B::FAdd, 1, { scalar(coordinate[axis]), b_.constant(opcode == 0x03 ? 0.5f : 0.0f) }),
					scalar(inverse[axis]) }));
			else if (offset)
				coordinate[axis] = one(binary(B::FAdd, 1, { scalar(coordinate[axis]),
					binary(B::FMul, 1, { scalar(inverse[axis]), b_.constant((float)offset * 0.5f) }) }));
		}
		uint32_t image_dimension = 1, width = 2;
		if (dimension == LATTE_TEXTURE_CUBE) {
			image_dimension = 3;
			width = 3;
			for (uint32_t axis = 0; axis < 2; axis++)
				coordinate[axis] = one(binary(B::FSub, 1, { scalar(coordinate[axis]), b_.constant(1.5f) }));
		} else if (dimension == LATTE_TEXTURE_3D || dimension == LATTE_TEXTURE_ARRAY) {
			image_dimension = 2;
			width = 3;
			if (dimension == LATTE_TEXTURE_ARRAY) {
				// A layer's middle in a volume of them.
				const uint32_t layer =
					glsl(B::Floor, 1, { binary(B::FAdd, 1, { scalar(coordinate[2]), b_.constant(0.5f) }) });
				coordinate[2] = one(binary(B::FMul, 1, { binary(B::FAdd, 1, { layer, b_.constant(0.5f) }),
					scalar(constant(LATTE_CONSTANT_TEXTURE_SLICES, (uint8_t)unit, 0, 0)) }));
			}
		}
		if (shadow && width != 2)
			throw Refusal{ "a comparison with a texture that isn't 2D" };
		const uint32_t image = sampler(unit, image_dimension, shadow);
		const Lane fourth = coordinate[3];
		if (opcode == 0x0F) {
			out_.gathered_textures |= 1u << unit;
			coordinate.resize(width);
			gather(image, to, picks, coordinate, inverse);
			return;
		}
		const Lane reference = opcode == 0x19 ? coordinate[2] : fourth;
		coordinate.resize(width);
		const uint32_t point = vector(coordinate);
		const bool zero_level = opcode == 0x03 || opcode == 0x13 || opcode == 0x1B || !key_.pixel;
		const bool given_level = (opcode == 0x11 || opcode == 0x19) && !zero_level;
		const bool explicit_level = zero_level || given_level;
		Words operands{ image, point };
		if (shadow)
			operands.push_back(scalar(reference));
		if (explicit_level) {
			operands.push_back(2);
			operands.push_back(given_level ? scalar(fourth) : b_.constant(0));
		} else if (opcode == 0x12) {
			operands.push_back(1);
			operands.push_back(scalar(fourth));
		} else if (opcode != 0x10 && opcode != 0x18) {
			refuse("texture opcode", opcode);
		}
		if (shadow) {
			const uint32_t value = b_.value(
				explicit_level ? B::ImageSampleDrefExplicitLod : B::ImageSampleDrefImplicitLod, b_.float_type(), operands);
			store(to, picks, Lanes(4, one(value)));
			return;
		}
		const uint32_t value = b_.value(
			explicit_level ? B::ImageSampleExplicitLod : B::ImageSampleImplicitLod, b_.floats(4), operands);
		store(to, picks, split(value, 4));
	}

	// The texture's 1 / width or 1 / height, where the fetch needs it.
	Lane constant_if(uint32_t opcode, uint32_t w2, uint32_t unit, uint32_t channel)
	{
		if (opcode == 0x03 || opcode == 0x0F || (w2 & 0x3FF) || opcode == 0x10)
			if (opcode != 0x10 || (w2 & 0x3FF))
				return constant(LATTE_CONSTANT_TEXTURE_SIZE, (uint8_t)unit, 0, channel);
		return constant_lane(0);
	}

	// The four texels bilinear filtering would blend, red of each: bottom left, bottom right, top right, top left as
	// GLSL has them, in Latte's order.
	void gather(uint32_t image, uint32_t to, const uint32_t picks[4], const Lanes &coordinate, const Lane inverse[2])
	{
		static const float corners[4][2] = { { 0.5f, -0.5f }, { -0.5f, 0.5f }, { 0.5f, 0.5f }, { -0.5f, -0.5f } };
		Lanes lanes(4, constant_lane(0));
		const uint32_t n = (uint32_t)coordinate.size();
		const uint32_t base = vector(coordinate);
		Lanes size{ inverse[0], inverse[1] };
		size.resize(n, constant_lane(0));
		for (uint32_t corner = 0; corner < 4; corner++) {
			if (std::find(picks, picks + 4, corner) == picks + 4)
				continue;
			Lanes corner_lanes{ constant_lane(corners[corner][0]), constant_lane(corners[corner][1]) };
			corner_lanes.resize(n, constant_lane(0));
			const uint32_t offset = binary(B::FMul, n, { vector(size), vector(corner_lanes) });
			lanes[corner] = split(b_.value(B::ImageSampleExplicitLod, b_.floats(4),
				{ image, binary(B::FAdd, n, { base, offset }), 2, b_.constant(0) }), 4)[0];
		}
		store(to, picks, lanes);
	}

	void store(uint32_t gpr, const uint32_t picks[4], const Lanes &lanes)
	{
		for (uint32_t channel = 0; channel < 4; channel++)
			if (picks[channel] < 4)
				write(gpr, channel, lanes[picks[channel]]);
			else if (picks[channel] != 7)
				write(gpr, channel, constant_lane(picks[channel] == 5 ? 1.0f : 0.0f));
	}
};

// Ranges of one source that meet become one, and each gets its place.
void place_constants(LatteShader &shader)
{
	std::vector<LatteConstantRange> &all = shader.constants;
	std::sort(all.begin(), all.end(), [](const LatteConstantRange &a, const LatteConstantRange &b) {
		return std::tie(a.kind, a.bank, a.index) < std::tie(b.kind, b.bank, b.index);
	});
	std::vector<LatteConstantRange> merged;
	for (const LatteConstantRange &range : all) {
		if (!merged.empty()) {
			LatteConstantRange &before = merged.back();
			if (before.kind == range.kind && before.bank == range.bank && range.index <= before.index + before.count) {
				before.count = (uint16_t)(std::max(before.index + before.count, range.index + range.count) - before.index);
				continue;
			}
		}
		merged.push_back(range);
	}
	uint32_t at = 0;
	for (const LatteConstantRange &range : merged)
		at += range.count;
	if (at > kConstantLimit) {
		// A block, or the registers, are taken whole where they are indexed, which is more than a shader reaches: the end
		// of the longest goes.
		const auto longest = std::max_element(merged.begin(), merged.end(),
			[](const LatteConstantRange &a, const LatteConstantRange &b) { return a.count < b.count; });
		const uint32_t excess = at - (kConstantLimit - kLiteralRoom);
		if (longest->kind <= LATTE_CONSTANT_REGISTER && longest->count > excess + kConstantLimit / 2)
			longest->count = (uint16_t)(longest->count - excess);
	}
	at = 0;
	for (LatteConstantRange &range : merged) {
		range.slot = (uint16_t)at;
		at += range.count;
	}
	if (at > kConstantLimit)
		refuse("float constants past the limit:", at);
	all = std::move(merged);
	shader.constant_count = at;
}

}

bool latte_shader_translate(
	const LatteShaderKey &key, const uint32_t *registers, const uint8_t *microcode, uint32_t bytes, LatteShader &shader)
{
	shader = {};
	try {
		LatteShader collected;
		std::vector<Block> blocks;
		Translator(key, registers, microcode, bytes, collected, nullptr, blocks).run();
		find_live(blocks);
		place_constants(collected);
		shader.constants = collected.constants;
		shader.constant_count = collected.constant_count;
		shader.bit_fields = collected.bit_fields;
		Translator(key, registers, microcode, bytes, shader, &collected, blocks).run();
	} catch (const Refusal &refusal) {
		shader.error = refusal.why;
	}
	return shader.error.empty();
}
