// Writes a SPIR-V module of one function.
#ifndef X360_SPIRV_BUILDER_H
#define X360_SPIRV_BUILDER_H

#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

class SpirvBuilder {
public:
	using Words = std::vector<uint32_t>;
	enum Op : uint32_t {
		ExtInstImport = 11, ExtInst = 12, MemoryModel = 14, EntryPoint = 15, ExecutionMode = 16, Capability = 17,
		TypeVoid = 19, TypeBool = 20, TypeInt = 21, TypeFloat = 22, TypeVector = 23, TypeImage = 25,
		TypeSampledImage = 27, TypeArray = 28, TypeStruct = 30, TypePointer = 32, TypeFunction = 33,
		Constant = 43, ConstantComposite = 44, Function = 54, FunctionEnd = 56, Variable = 59, Load = 61, Store = 62,
		AccessChain = 65, Decorate = 71, MemberDecorate = 72, VectorShuffle = 79, CompositeConstruct = 80,
		CompositeExtract = 81, ImageSampleImplicitLod = 87, ImageSampleExplicitLod = 88, ImageSampleDrefImplicitLod = 89,
		ImageSampleDrefExplicitLod = 90, ConvertFToS = 110, FNegate = 127, IAdd = 128, FAdd = 129, FSub = 131, FMul = 133,
		FDiv = 136, Dot = 148, Select = 169, FOrdEqual = 180, FUnordNotEqual = 183, FOrdLessThan = 184,
		FOrdGreaterThan = 186, FOrdLessThanEqual = 188, FOrdGreaterThanEqual = 190, LoopMerge = 246, SelectionMerge = 247,
		Label = 248, Branch = 249, BranchConditional = 250, Kill = 252, Return = 253,
	};
	enum Glsl : uint32_t {
		FAbs = 4, Floor = 8, Fract = 10, Trunc = 3, Sin = 13, Cos = 14, Exp2 = 29, Log2 = 30, Sqrt = 31,
		InverseSqrt = 32, FMin = 37, FMax = 40, FClamp = 43,
	};
	enum Storage : uint32_t { UniformConstant = 0, Input = 1, Uniform = 2, Output = 3, Private = 6, InFunction = 7 };

	uint32_t id() { return next_++; }

	uint32_t type(uint32_t op, const Words &operands) { return unique(types_, op, operands, false); }
	uint32_t float_type() { return type(TypeFloat, { 32 }); }
	uint32_t int_type() { return type(TypeInt, { 32, 1 }); }
	uint32_t bool_type() { return type(TypeBool, {}); }
	// n floats or bools; 1 is the scalar.
	uint32_t floats(uint32_t n) { return n == 1 ? float_type() : type(TypeVector, { float_type(), n }); }
	uint32_t bools(uint32_t n) { return n == 1 ? bool_type() : type(TypeVector, { bool_type(), n }); }
	uint32_t pointer(uint32_t storage, uint32_t to) { return type(TypePointer, { storage, to }); }

	uint32_t constant(float value)
	{
		uint32_t word;
		std::memcpy(&word, &value, sizeof word);
		return unique(types_, Constant, { float_type(), word }, true);
	}
	uint32_t constant_int(int32_t value) { return unique(types_, Constant, { int_type(), (uint32_t)value }, true); }
	uint32_t constant_vector(const Words &scalars)
	{
		Words operands{ floats((uint32_t)scalars.size()) };
		operands.insert(operands.end(), scalars.begin(), scalars.end());
		return unique(types_, ConstantComposite, operands, true);
	}

	uint32_t global(uint32_t storage, uint32_t type)
	{
		const uint32_t result = id();
		write(types_, Variable, { pointer(storage, type), result, storage });
		if (storage == Input || storage == Output)
			interface_.push_back(result);
		return result;
	}
	uint32_t local(uint32_t type)
	{
		const uint32_t result = id();
		write(locals_, Variable, { pointer(InFunction, type), result, InFunction });
		return result;
	}
	void decorate(Words operands) { write(decorations_, Decorate, operands); }
	void decorate_member(Words operands) { write(decorations_, MemberDecorate, operands); }

	// An instruction with a result, the same one again where a block already has it.
	uint32_t value(uint32_t op, uint32_t type, const Words &operands)
	{
		std::pair<uint32_t, Words> key(op, operands);
		key.second.push_back(type);
		const auto found = values_.find(key);
		if (found != values_.end())
			return found->second;
		const uint32_t result = fresh(op, type, operands);
		values_.emplace(std::move(key), result);
		return result;
	}
	uint32_t fresh(uint32_t op, uint32_t type, const Words &operands)
	{
		const uint32_t result = id();
		Words all{ type, result };
		all.insert(all.end(), operands.begin(), operands.end());
		write(body_, op, all);
		return result;
	}
	uint32_t glsl(uint32_t function, uint32_t type, const Words &operands)
	{
		Words all{ kGlslImport, function };
		all.insert(all.end(), operands.begin(), operands.end());
		return value(ExtInst, type, all);
	}
	void statement(uint32_t op, const Words &operands) { write(body_, op, operands); }
	void prologue(uint32_t op, const Words &operands) { write(prologue_, op, operands); }
	void label(uint32_t label)
	{
		write(body_, Label, { label });
		values_.clear();
	}

	Words finish(bool pixel, bool writes_depth)
	{
		Words module{ 0x07230203, 0x00010000, 0, 0, 0 };
		write(module, Capability, { 1 });
		Words import{ kGlslImport };
		append_string(import, "GLSL.std.450");
		write(module, ExtInstImport, import);
		write(module, MemoryModel, { 0, 1 });
		const uint32_t void_type = type(TypeVoid, {}), function_type = type(TypeFunction, { void_type });
		const uint32_t main = id(), entry = id();
		Words point{ pixel ? 4u : 0u, main };
		append_string(point, "main");
		point.insert(point.end(), interface_.begin(), interface_.end());
		write(module, EntryPoint, point);
		if (pixel) {
			write(module, ExecutionMode, { main, 7 });
			if (writes_depth)
				write(module, ExecutionMode, { main, 12 });
		}
		for (const Words *part : { &decorations_, &types_ })
			module.insert(module.end(), part->begin(), part->end());
		write(module, Function, { void_type, main, 0, function_type });
		write(module, Label, { entry });
		for (const Words *part : { &locals_, &prologue_, &body_ })
			module.insert(module.end(), part->begin(), part->end());
		write(module, Return, {});
		write(module, FunctionEnd, {});
		module[3] = next_;
		return module;
	}

private:
	static constexpr uint32_t kGlslImport = 1;
	uint32_t next_ = 2;
	Words decorations_, types_, locals_, prologue_, body_, interface_;
	std::map<std::pair<uint32_t, Words>, uint32_t> unique_, values_;

	static void write(Words &to, uint32_t op, const Words &operands)
	{
		to.push_back((uint32_t)(operands.size() + 1) << 16 | op);
		to.insert(to.end(), operands.begin(), operands.end());
	}
	static void append_string(Words &to, const std::string &text)
	{
		for (size_t at = 0; at <= text.size(); at += 4) {
			uint32_t word = 0;
			for (size_t byte = 0; byte < 4 && at + byte < text.size(); byte++)
				word |= (uint32_t)(uint8_t)text[at + byte] << (8 * byte);
			to.push_back(word);
		}
	}
	// typed: the first operand is the result's type, which goes before the result.
	uint32_t unique(Words &to, uint32_t op, const Words &operands, bool typed)
	{
		const auto found = unique_.find({ op, operands });
		if (found != unique_.end())
			return found->second;
		const uint32_t result = id();
		Words all = operands;
		all.insert(all.begin() + typed, result);
		write(to, op, all);
		unique_.emplace(std::make_pair(op, operands), result);
		return result;
	}
};

#endif
