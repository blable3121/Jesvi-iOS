// AirReflect.h: what a Metal library says about its visible ("stitchable") functions, read from the AIR itself (Starbite, iOS 27
// port). Plain C++17, no Objective-C and nothing of the driver, so it is tested on the host: tools/ios27/metal2/tests/
// air-reflect-test.cpp (run tools/ios27/metal2/tests/air-reflect-test.sh).
//
// Why: Core Image asks every function of a kernel library for its return type and its arguments (-returnType, -arguments) and
// compares them with what its own kernel-language front end worked out; a function object that answers nil to both is a trap in
// +[CIKernel kernelsWithString:] ("type reflection is not consistent", 0 arguments on the Metal side). The frontend's function
// objects (NBFunction) answer from here.
//
// Where the facts are: the Metal compiler writes, for each [[visible]] function, one operand of the module's named metadata
// `air.visible`:
//      !{ <the function>, !outputs, !inputs [, !stitching] }
// and for a [[stitchable]] one the fourth operand
//      !{ !"air.stitching_info", <return: null for void, else a stitching type>, <one air.stitching_argument per SOURCE argument> }
//      !{ !"air.stitching_argument", <stitching type>, !"name" }     (no name in a function that was itself made by stitching)
//      !{ !"air.stitching_type", <type description>, <4 helper functions> }
// A type description is a node whose first operand names it, then size and alignment in bytes:
//      air.float_type air.half_type air.int_type air.uint_type air.short_type air.ushort_type air.char_type air.uchar_type
//      air.bool_type air.long_type air.ulong_type                              { name, size, align, x }
//      air.vector_type   { name, size, align, x, element, count }
//      air.matrix_type   { name, size, align, x, element, columns, rows }
//      air.array_type    { name, size, align, x, element, count }
//      air.pointer_type  { name, size, align, x, element }
//      air.lvalue_reference_type  { name, size, align, x, element }: read as a pointer
//      air.struct_type   { name, size, align, x, !"type name", !{ fields } }    field: { !"air.record_field", offset, align, type,
//                                                                                        !"name", x }
//      air.texture_*_type air.depth_*_type { name, size, align, x, texel type, !"sample"|"read"|"write"|"read_write" }
//      air.sampler_type  { name, size, align, x }
// The !inputs list is NOT what is wanted: it describes the function after the compiler split struct arguments into their fields.
// (Read off the output of the Metal compiler for our own sources, tests/air-reflect-*.metal; the numbers given to the types are
// Metal's public MTLDataType values.)
//
// The reader below understands exactly as much of LLVM bitcode as that needs: the bit stream with its abbreviations, the module's
// global value list (to number values and name functions: string table or value symbol table), the module's constants (integers),
// and the module-level metadata. Function bodies are skipped by their length. Anything it does not understand in those parts is
// an error with a reason, never a guess.
#pragma once
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace airreflect {

// Metal's data type numbers (MTLDataType), the ones a type description can give.
enum : unsigned {
	DTNone = 0, DTStruct = 1, DTArray = 2, DTFloat = 3, DTFloat2x2 = 7, DTHalf = 16, DTHalf2x2 = 20, DTInt = 29, DTUInt = 33,
	DTShort = 37, DTUShort = 41, DTChar = 45, DTUChar = 49, DTBool = 53, DTTexture = 58, DTSampler = 59, DTPointer = 60,
	DTVoid = 61,   // what a stitchable function without a return value reports as its return type
	DTLong = 81, DTULong = 85,
};

// How Metal classes an argument of a visible function (the `type` of its binding object): these are the values a real Metal
// device was seen to report for stitchable functions.
enum : unsigned { ArgTexture = 2, ArgSampler = 3, ArgValue = 18, ArgPointer = 28, ArgStruct = 29 };

struct Type;
struct Member {
	std::string name;
	uint64_t offset = 0;
	std::shared_ptr<Type> type;
};
struct Type {
	enum Kind { Scalar, Vector, Matrix, Struct, Array, Pointer, Texture, Sampler, Void } kind = Void;
	unsigned dataType = DTNone;   // MTLDataType
	uint64_t size = 0, align = 0; // bytes
	std::string typeName;         // Struct: the source name, with namespaces ("coreimage::sampler")
	std::vector<Member> members;  // Struct
	std::shared_ptr<Type> element; // Array, Pointer; Texture: the texel type
	uint64_t count = 0;           // Array: elements
	std::string textureKind;      // Texture: "texture_2d", "depth_2d", ...
	std::string access;           // Texture: "sample", "read", "write", "read_write"
};
struct Argument {
	std::string name;
	unsigned argType = ArgValue;
	Type type;
};
struct Function {
	std::string name;
	bool stitchable = false;      // has stitching information: returnType and arguments are known
	Type returnType;              // stitchable only (Void when the function returns nothing)
	std::vector<Argument> arguments; // stitchable only
};

namespace detail {

struct Bits {
	const uint8_t *p = nullptr;
	uint64_t nbits = 0, at = 0;
	bool bad = false;
	uint64_t fixed(unsigned n)
	{
		if (n == 0) return 0;
		if (n > 64 || at + n > nbits) { bad = true; at = nbits; return 0; }
		uint64_t v = 0;
		for (unsigned i = 0; i < n;) {
			uint64_t byte = (at + i) >> 3;
			unsigned shift = (unsigned)((at + i) & 7), take = 8 - shift;
			if (take > n - i) take = n - i;
			v |= (uint64_t)((p[byte] >> shift) & ((1u << take) - 1)) << i;
			i += take;
		}
		at += n;
		return v;
	}
	uint64_t vbr(unsigned n)
	{
		if (n < 2 || n > 32) { bad = true; return 0; }
		uint64_t v = 0, hi = 1ull << (n - 1);
		for (unsigned shift = 0;; shift += n - 1) {
			uint64_t piece = fixed(n);
			if (bad) return 0;
			if (shift < 64) v |= (piece & (hi - 1)) << shift;
			if (!(piece & hi)) return v;
			if (shift > 70) { bad = true; return 0; }
		}
	}
	void align32() { at = (at + 31) & ~31ull; if (at > nbits) { bad = true; at = nbits; } }
};

struct AbbrevOp { bool literal = false; uint64_t value = 0; unsigned enc = 0; };   // enc: 1 fixed 2 vbr 3 array 4 char6 5 blob
typedef std::vector<AbbrevOp> Abbrev;

struct Record {
	unsigned code = 0;
	std::vector<uint64_t> ops;
	const uint8_t *blob = nullptr;
	uint64_t blobSize = 0;
};

enum { EndBlock = 0, EnterSubblock = 1, DefineAbbrev = 2, UnabbrevRecord = 3 };
enum { BlockInfo = 0, BlockModule = 8, BlockConstants = 11, BlockFunction = 12, BlockVST = 14, BlockMetadata = 15, BlockStrtab = 23 };

struct MD {
	enum Kind { String, Value, Node, Other } kind = Other;
	std::string str;
	uint64_t value = 0;                // Value: the module value number
	std::vector<uint64_t> ops;         // Node: metadata number + 1, 0 for null
};

struct Module {
	std::string error;
	unsigned version = 0;
	// module values in numbering order
	struct Value { enum Kind { Global, Func, Const } kind = Const; bool isInt = false; int64_t i = 0; std::string name;
		uint64_t strOff = 0, strSize = 0; };
	std::vector<Value> values;
	std::vector<MD> md;
	std::map<std::string, std::vector<uint64_t>> named;
	std::string strtab;
	bool sawConstants = false;
	bool fail(const std::string &why) { if (error.empty()) error = why; return false; }
};

static inline char char6(unsigned v)
{
	return v < 26 ? (char)('a' + v) : v < 52 ? (char)('A' + v - 26) : v < 62 ? (char)('0' + v - 52) : v == 62 ? '.' : '_';
}

struct Reader {
	Bits b;
	Module &m;
	std::map<unsigned, std::vector<Abbrev>> blockInfo;
	explicit Reader(Module &mod) : m(mod) {}

	bool readAbbrev(std::vector<Abbrev> &list)
	{
		Abbrev a;
		uint64_t n = b.vbr(5);
		if (b.bad || n > 4096) return m.fail("abbreviation definition is cut short");
		for (uint64_t i = 0; i < n; i++) {
			AbbrevOp op;
			op.literal = b.fixed(1);
			if (op.literal) op.value = b.vbr(8);
			else {
				op.enc = (unsigned)b.fixed(3);
				if (op.enc == 1 || op.enc == 2) op.value = b.vbr(5);
				else if (op.enc < 1 || op.enc > 5) return m.fail("abbreviation with an unknown encoding");
			}
			a.push_back(op);
		}
		if (b.bad) return m.fail("abbreviation definition is cut short");
		list.push_back(a);
		return true;
	}
	uint64_t scalar(const AbbrevOp &op)
	{
		if (op.literal) return op.value;
		if (op.enc == 1) return b.fixed((unsigned)op.value);
		if (op.enc == 2) return op.value ? b.vbr((unsigned)op.value) : 0;
		if (op.enc == 4) return (uint64_t)(unsigned char)char6((unsigned)b.fixed(6));
		b.bad = true;
		return 0;
	}
	bool readRecord(unsigned id, const std::vector<Abbrev> &abbrevs, Record &r)
	{
		r.ops.clear(); r.blob = nullptr; r.blobSize = 0;
		if (id == UnabbrevRecord) {
			r.code = (unsigned)b.vbr(6);
			uint64_t n = b.vbr(6);
			if (b.bad || n > (b.nbits - b.at)) return m.fail("record is cut short");
			r.ops.reserve(n);
			for (uint64_t i = 0; i < n; i++) r.ops.push_back(b.vbr(6));
			return !b.bad || m.fail("record is cut short");
		}
		if (id < 4 || id - 4 >= abbrevs.size()) return m.fail("record uses an abbreviation that was never defined");
		const Abbrev &a = abbrevs[id - 4];
		bool first = true;
		auto put = [&](uint64_t v) { if (first) { r.code = (unsigned)v; first = false; } else r.ops.push_back(v); };
		for (size_t i = 0; i < a.size(); i++) {
			const AbbrevOp &op = a[i];
			if (!op.literal && op.enc == 3) {
				if (i + 2 != a.size()) return m.fail("abbreviation array is not followed by exactly its element");
				uint64_t n = b.vbr(6);
				if (b.bad || n > (b.nbits - b.at)) return m.fail("record is cut short");
				for (uint64_t k = 0; k < n; k++) put(scalar(a[i + 1]));
				break;
			}
			if (!op.literal && op.enc == 5) {
				uint64_t n = b.vbr(6);
				b.align32();
				if (b.bad || n > (b.nbits - b.at) / 8) return m.fail("blob runs past the stream");
				r.blob = b.p + b.at / 8; r.blobSize = n;
				b.at += n * 8;
				b.align32();
				continue;
			}
			put(scalar(op));
		}
		if (first) return m.fail("abbreviation without a record code");
		return !b.bad || m.fail("record is cut short");
	}
	// enters a block whose id was just read; the callback gets each record; sub-blocks go to `sub` (false: skip them)
	bool block(unsigned blockId, const std::function<bool(Record &)> &onRecord, const std::function<bool(unsigned, unsigned)> &onBlock,
	           unsigned depth = 0)
	{
		if (depth > 8) return m.fail("blocks nested too deep");
		unsigned width = (unsigned)b.vbr(4);
		b.align32();
		uint64_t words = b.fixed(32);
		if (b.bad || width < 2 || width > 32 || words * 32 > b.nbits - b.at) return m.fail("block header is cut short or wrong");
		uint64_t end = b.at + words * 32;
		std::vector<Abbrev> abbrevs;
		auto info = blockInfo.find(blockId);
		if (info != blockInfo.end()) abbrevs = info->second;
		unsigned infoTarget = ~0u;
		Record r;
		for (;;) {
			if (b.at >= end) return m.fail("block ends without its end marker");
			unsigned id = (unsigned)b.fixed(width);
			if (b.bad) return m.fail("block is cut short");
			if (id == EndBlock) { b.align32(); if (b.at != end) return m.fail("block length does not match its contents"); return true; }
			if (id == EnterSubblock) {
				unsigned sub = (unsigned)b.vbr(8);
				if (b.bad) return m.fail("block is cut short");
				if (sub == BlockInfo) {   // abbreviations for other blocks: wherever it stands (inside the module, in older files)
					if (!block(BlockInfo, [](Record &) { return true; }, [&](unsigned, unsigned) { return skipBlock(); }, depth + 1)) return false;
				} else if (!onBlock(sub, depth + 1)) return false;
				continue;
			}
			if (id == DefineAbbrev) {
				if (blockId == BlockInfo) {
					if (infoTarget == ~0u) return m.fail("block info abbreviation before its block id");
					if (!readAbbrev(blockInfo[infoTarget])) return false;
				} else if (!readAbbrev(abbrevs)) return false;
				continue;
			}
			if (!readRecord(id, abbrevs, r)) return false;
			if (blockId == BlockInfo) { if (r.code == 1 && !r.ops.empty()) infoTarget = (unsigned)r.ops[0]; continue; }
			if (!onRecord(r)) return false;
		}
	}
	bool skipBlock()
	{
		b.vbr(4);
		b.align32();
		uint64_t words = b.fixed(32);
		if (b.bad || words * 32 > b.nbits - b.at) return m.fail("block header is cut short");
		b.at += words * 32;
		return true;
	}
	static std::string chars(const std::vector<uint64_t> &ops, size_t from)
	{
		std::string s;
		for (size_t i = from; i < ops.size(); i++) s.push_back((char)ops[i]);
		return s;
	}

	bool constants()
	{
		return block(BlockConstants, [&](Record &r) {
			if (r.code == 1) return true;                      // SETTYPE: no value
			Module::Value v;
			if (r.code == 4 && !r.ops.empty()) {               // INTEGER: sign in the low bit
				v.isInt = true;
				v.i = (r.ops[0] & 1) ? -(int64_t)(r.ops[0] >> 1) : (int64_t)(r.ops[0] >> 1);
			} else if (r.code == 2) v.isInt = true;            // NULL: the zero of its type (how `i32 0` is written)
			m.values.push_back(v);
			return true;
		}, [&](unsigned, unsigned) { return skipBlock(); }, 2);
	}
	bool metadata()
	{
		std::string pendingName;
		return block(BlockMetadata, [&](Record &r) {
			switch (r.code) {
			case 1: { MD d; d.kind = MD::String; d.str = chars(r.ops, 0); m.md.push_back(d); return true; }   // STRING_OLD
			case 2: {                                                                                             // VALUE [type, value]
				if (r.ops.size() < 2) return m.fail("metadata value record is too short");
				MD d; d.kind = MD::Value; d.value = r.ops[1]; m.md.push_back(d); return true; }
			case 3: case 5: { MD d; d.kind = MD::Node; d.ops = r.ops; m.md.push_back(d); return true; }           // NODE, DISTINCT_NODE
			case 4: pendingName = chars(r.ops, 0); return true;                                                   // NAME
			case 10: m.named[pendingName] = r.ops; pendingName.clear(); return true;                              // NAMED_NODE
			case 6: case 36: case 38: case 39: return true;               // KIND, GLOBAL_DECL_ATTACHMENT, INDEX_OFFSET, INDEX: no number
			case 35: {                                                                                            // STRINGS [count, offset] blob
				if (r.ops.size() < 2 || !r.blob || r.ops[1] > r.blobSize) return m.fail("metadata strings record is wrong");
				Bits lens; lens.p = r.blob; lens.nbits = r.ops[1] * 8;
				uint64_t at = r.ops[1];
				if (r.ops[0] > lens.nbits) return m.fail("metadata strings count exceeds its lengths");
				for (uint64_t i = 0; i < r.ops[0]; i++) {
					uint64_t n = lens.vbr(6);
					if (lens.bad || n > r.blobSize - at) return m.fail("metadata string runs past its record");
					MD d; d.kind = MD::String; d.str.assign((const char *)r.blob + at, (size_t)n); m.md.push_back(d);
					at += n;
				}
				return true; }
			default: m.md.push_back(MD()); return true;                    // debug information and the like: keeps its number
			}
		}, [&](unsigned, unsigned) { return skipBlock(); }, 2);
	}
	bool symtab()
	{
		return block(BlockVST, [&](Record &r) {
			size_t from = r.code == 1 ? 1 : r.code == 3 ? 2 : 0;         // ENTRY [value, chars], FNENTRY [value, offset, chars]
			if (!from || r.ops.size() < from) return true;
			if (r.ops[0] < m.values.size()) m.values[(size_t)r.ops[0]].name = chars(r.ops, from);
			return true;
		}, [&](unsigned, unsigned) { return skipBlock(); }, 2);
	}
	bool module()
	{
		return block(BlockModule, [&](Record &r) {
			if (r.code == 1 && !r.ops.empty()) { m.version = (unsigned)r.ops[0]; return true; }
			if (r.code == 7 || r.code == 8 || r.code == 9 || r.code == 14 || r.code == 15) {   // GLOBALVAR FUNCTION ALIAS(_OLD) IFUNC
				Module::Value v;
				v.kind = r.code == 8 ? Module::Value::Func : Module::Value::Global;
				if (m.version >= 2 && r.ops.size() >= 2) { v.strOff = r.ops[0]; v.strSize = r.ops[1]; }
				if (!m.md.empty() || m.sawConstants) return m.fail("a global value after the module's constants or metadata");
				m.values.push_back(v);
			}
			return true;
		}, [&](unsigned sub, unsigned) {
			if (sub == BlockConstants) { m.sawConstants = true; return constants(); }
			if (sub == BlockMetadata) return metadata();
			if (sub == BlockVST) return symtab();
			return skipBlock();
		}, 1);
	}
	bool run(const uint8_t *data, size_t size)
	{
		if (size >= 20 && data[0] == 0xde && data[1] == 0xc0 && data[2] == 0x17 && data[3] == 0x0b) {   // the wrapper: offset, size
			uint64_t off = data[8] | data[9] << 8 | data[10] << 16 | (uint64_t)data[11] << 24;
			uint64_t len = data[12] | data[13] << 8 | data[14] << 16 | (uint64_t)data[15] << 24;
			if (off > size || len > size - off) return m.fail("bitcode wrapper points past the data");
			data += off; size = (size_t)len;
		}
		if (size < 8 || data[0] != 'B' || data[1] != 'C' || data[2] != 0xc0 || data[3] != 0xde) return m.fail("not LLVM bitcode");
		b.p = data; b.nbits = (uint64_t)(size & ~(size_t)3) * 8; b.at = 32;
		bool sawModule = false;
		while (b.at + 32 <= b.nbits) {
			unsigned id = (unsigned)b.fixed(2);
			if (id != EnterSubblock) return m.fail("something other than a block at the top of the bitcode");
			unsigned blockId = (unsigned)b.vbr(8);
			if (b.bad) return m.fail("bitcode is cut short");
			bool ok;
			if (blockId == BlockInfo) ok = block(BlockInfo, [](Record &) { return true; }, [&](unsigned, unsigned) { return skipBlock(); });
			else if (blockId == BlockModule && !sawModule) { sawModule = true; ok = module(); }
			else if (blockId == BlockStrtab)
				ok = block(BlockStrtab, [&](Record &r) { if (r.code == 1 && r.blob) m.strtab.assign((const char *)r.blob, (size_t)r.blobSize);
					return true; }, [&](unsigned, unsigned) { return skipBlock(); });
			else ok = skipBlock();
			if (!ok) return false;
		}
		if (!sawModule) return m.fail("bitcode without a module");
		for (auto &v : m.values)
			if (v.kind != Module::Value::Const && v.name.empty() && v.strSize) {
				if (v.strOff > m.strtab.size() || v.strSize > m.strtab.size() - v.strOff) return m.fail("a name outside the string table");
				v.name = m.strtab.substr((size_t)v.strOff, (size_t)v.strSize);
			}
		return true;
	}
};

// ---- the metadata's meaning ----
struct Meaning {
	Module &m;
	explicit Meaning(Module &mod) : m(mod) {}
	const MD *at(uint64_t plusOne) const { return plusOne && plusOne - 1 < m.md.size() ? &m.md[(size_t)(plusOne - 1)] : nullptr; }
	const MD *op(const MD *n, size_t i) const { return n && n->kind == MD::Node && i < n->ops.size() ? at(n->ops[i]) : nullptr; }
	bool str(const MD *d, std::string &out) const { if (!d || d->kind != MD::String) return false; out = d->str; return true; }
	bool integer(const MD *d, uint64_t &out) const
	{
		if (!d || d->kind != MD::Value || d->value >= m.values.size()) return false;
		const Module::Value &v = m.values[(size_t)d->value];
		if (!v.isInt || v.i < 0) return false;
		out = (uint64_t)v.i;
		return true;
	}
	bool type(const MD *d, Type &t, unsigned depth = 0)
	{
		std::string kind;
		if (depth > 16) return m.fail("type description nested too deep");
		if (!str(op(d, 0), kind) || kind.compare(0, 4, "air.") != 0) return m.fail("type description without a name");
		if (!integer(op(d, 1), t.size) || !integer(op(d, 2), t.align)) return m.fail(kind + ": size or alignment is not a number");
		static const struct { const char *name; unsigned dt; } scalars[] = {
			{"air.float_type", DTFloat}, {"air.half_type", DTHalf}, {"air.int_type", DTInt}, {"air.uint_type", DTUInt},
			{"air.short_type", DTShort}, {"air.ushort_type", DTUShort}, {"air.char_type", DTChar}, {"air.uchar_type", DTUChar},
			{"air.bool_type", DTBool}, {"air.long_type", DTLong}, {"air.ulong_type", DTULong},
		};
		for (auto &s : scalars)
			if (kind == s.name) { t.kind = Type::Scalar; t.dataType = s.dt; return true; }
		if (kind == "air.vector_type" || kind == "air.matrix_type") {
			Type e;
			uint64_t n = 0, rows = 0;
			if (!type(op(d, 4), e, depth + 1)) return false;
			if (e.kind != Type::Scalar || !integer(op(d, 5), n)) return m.fail(kind + ": element or count is wrong");
			if (kind == "air.vector_type") {
				if (n < 2 || n > 4) return m.fail("vector of an unsupported length");
				t.kind = Type::Vector; t.dataType = e.dataType + (unsigned)n - 1;
				return true;
			}
			if (!integer(op(d, 6), rows) || n < 2 || n > 4 || rows < 2 || rows > 4) return m.fail("matrix of an unsupported shape");
			if (e.dataType != DTFloat && e.dataType != DTHalf) return m.fail("matrix of an unsupported element type");
			t.kind = Type::Matrix;
			t.dataType = (e.dataType == DTFloat ? DTFloat2x2 : DTHalf2x2) + (unsigned)(n - 2) * 3 + (unsigned)(rows - 2);
			return true;
		}
		// A reference (constant float4x4& in a struct, as Core Image's sampler has) is described like a pointer and a device
		// reports it as one.
		const bool pointer = kind == "air.pointer_type" || kind == "air.lvalue_reference_type";
		if (kind == "air.array_type" || pointer) {
			t.element = std::make_shared<Type>();
			if (!type(op(d, 4), *t.element, depth + 1)) return false;
			if (pointer) { t.kind = Type::Pointer; t.dataType = DTPointer; return true; }
			if (!integer(op(d, 5), t.count)) return m.fail("array without a length");
			t.kind = Type::Array; t.dataType = DTArray;
			return true;
		}
		if (kind == "air.struct_type") {
			const MD *fields = op(d, 5);
			if (!str(op(d, 4), t.typeName) || !fields || fields->kind != MD::Node) return m.fail("struct without a name or fields");
			t.kind = Type::Struct; t.dataType = DTStruct;
			for (size_t i = 0; i < fields->ops.size(); i++) {
				const MD *f = op(fields, i);
				std::string tag;
				Member mem;
				mem.type = std::make_shared<Type>();
				if (!str(op(f, 0), tag) || tag != "air.record_field" || !integer(op(f, 1), mem.offset) || !str(op(f, 4), mem.name))
					return m.fail("struct " + t.typeName + ": field " + std::to_string(i) + " is not a record field");
				if (!type(op(f, 3), *mem.type, depth + 1)) return false;
				t.members.push_back(mem);
			}
			return true;
		}
		if (kind == "air.sampler_type") { t.kind = Type::Sampler; t.dataType = DTSampler; return true; }
		size_t n = kind.size();
		if (n > 9 && kind.compare(n - 5, 5, "_type") == 0 && (kind.compare(4, 8, "texture_") == 0 || kind.compare(4, 6, "depth_") == 0)) {
			t.kind = Type::Texture; t.dataType = DTTexture; t.textureKind = kind.substr(4, n - 9);
			t.element = std::make_shared<Type>();
			if (!type(op(d, 4), *t.element, depth + 1) || !str(op(d, 5), t.access)) return m.fail(kind + ": texel type or access is missing");
			return true;
		}
		return m.fail("type description " + kind + " is not known");
	}
	bool stitchingType(const MD *d, Type &t)
	{
		std::string tag;
		if (!str(op(d, 0), tag) || tag != "air.stitching_type") return m.fail("stitching type without its tag");
		return type(op(d, 1), t);
	}
	bool functions(std::vector<Function> &out)
	{
		auto it = m.named.find("air.visible");
		if (it == m.named.end()) return true;
		for (uint64_t id : it->second) {
			const MD *entry = id < m.md.size() ? &m.md[(size_t)id] : nullptr;
			const MD *fn = op(entry, 0);
			if (!fn || fn->kind != MD::Value || fn->value >= m.values.size() || m.values[(size_t)fn->value].kind != Module::Value::Func)
				return m.fail("air.visible entry does not start with a function");
			Function f;
			f.name = m.values[(size_t)fn->value].name;
			if (f.name.empty()) return m.fail("air.visible function without a name");
			const MD *info = op(entry, 3);
			std::string tag;
			if (info) {
				if (!str(op(info, 0), tag) || tag != "air.stitching_info") return m.fail(f.name + ": fourth operand is not stitching information");
				f.stitchable = true;
				if (info->ops.size() < 2) return m.fail(f.name + ": stitching information without a return entry");
				if (info->ops[1] == 0) { f.returnType.kind = Type::Void; f.returnType.dataType = DTVoid; }
				else if (!stitchingType(op(info, 1), f.returnType)) return false;
				for (size_t i = 2; i < info->ops.size(); i++) {
					const MD *a = op(info, i);
					Argument arg;
					if (!str(op(a, 0), tag) || tag != "air.stitching_argument")
						return m.fail(f.name + ": argument " + std::to_string(i - 2) + " is not a stitching argument");
					if (a->ops.size() > 2 && !str(op(a, 2), arg.name))   // no third operand: a function made by stitching, whose
						return m.fail(f.name + ": argument " + std::to_string(i - 2) + " has a name that is not a string");   // arguments have no names
					if (!stitchingType(op(a, 1), arg.type)) return false;
					arg.argType = arg.type.kind == Type::Struct ? ArgStruct : arg.type.kind == Type::Pointer ? ArgPointer :
					              arg.type.kind == Type::Texture ? ArgTexture : arg.type.kind == Type::Sampler ? ArgSampler : ArgValue;
					f.arguments.push_back(arg);
				}
			}
			out.push_back(f);
		}
		return true;
	}
};

static inline uint64_t rd64(const uint8_t *p) { uint64_t v = 0; for (int i = 7; i >= 0; i--) v = v << 8 | p[i]; return v; }
static inline uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static inline uint32_t rd32be(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

}   // namespace detail

// The visible functions of one AIR module (LLVM bitcode, with or without the wrapper). False and `error` when the module cannot be
// read or its air.visible metadata is not of the shape described above. A module without visible functions is true and empty.
static inline bool reflectModule(const void *data, size_t size, std::vector<Function> &out, std::string &error)
{
	detail::Module m;
	detail::Reader r(m);
	if (!data || !r.run((const uint8_t *)data, size)) { error = m.error.empty() ? "no data" : m.error; return false; }
	detail::Meaning mean(m);
	std::vector<Function> found;
	if (!mean.functions(found)) { error = m.error; return false; }
	out.insert(out.end(), found.begin(), found.end());
	return true;
}

// The same for a whole library: an MTLB container (.metallib; also the universal wrapper around several, where the slice of AIR
// is taken) or one bare module. Each function of the container has its own module; a visible function is reported once, from the
// module of the entry that carries its name.
static inline bool reflectLibrary(const void *data, size_t size, std::vector<Function> &out, std::string &error,
                                  const char *only = nullptr)   // only: just the function of this name (its module alone is read)
{
	using namespace detail;
	const uint8_t *b = (const uint8_t *)data;
	if (!b || size < 4) { error = "no data"; return false; }
	if (size >= 8 && rd32be(b) == 0xcafebabeu) {
		uint32_t n = rd32be(b + 4);
		if (n == 0 || n > 16 || 8 + (uint64_t)n * 20 > size) { error = "universal library header runs past the data"; return false; }
		std::string last = "universal library without a slice of AIR";
		for (uint32_t i = 0; i < n; i++) {
			uint64_t off = rd32be(b + 8 + i * 20 + 8), len = rd32be(b + 8 + i * 20 + 12);
			std::vector<Function> found;
			if (off <= size && len <= size - off && len >= 4 && !memcmp(b + off, "MTLB", 4) && reflectLibrary(b + off, (size_t)len, found, last, only)) {
				out.insert(out.end(), found.begin(), found.end());
				return true;
			}
		}
		error = last;
		return false;
	}
	if (memcmp(b, "MTLB", 4) != 0) {
		std::vector<Function> all;
		if (!reflectModule(data, size, all, error)) return false;
		for (auto &f : all)
			if (!only || f.name == only) out.push_back(f);
		return true;
	}
	if (size < 0x58) { error = "library header is cut short"; return false; }
	uint64_t funcs = rd64(b + 0x18), bcOff = rd64(b + 0x48), bcLen = rd64(b + 0x50);
	if (funcs > size || size - funcs < 4 || bcOff > size || bcLen > size - bcOff) { error = "library header points past the data"; return false; }
	const uint8_t *p = b + funcs, *end = b + size;
	uint32_t count = rd32(p);
	p += 4;
	// An entry with no OFFT, or an MDSZ of 0, has no module in this library and is passed over; a library written without MDSZ
	// gives each module the room up to the next module's offset (or the section's end). After UniXNU NativeMetal's mtlb_parser.cpp
	// (BSD-2-Clause-Patent, cd6ba94); before, one such entry made the whole library unreadable. tools/mesa/air/air_metallib.c
	// reads the container the same way.
	struct Entry { std::string name; uint64_t off, size; bool sized; };
	std::vector<Entry> entries;
	for (uint32_t i = 0; i < count; i++) {
		if (end - p < 4) { error = "function list runs past the data"; return false; }
		uint32_t len = rd32(p);
		if (len < 4 || (uint64_t)(end - p) < len) { error = "function entry runs past the data"; return false; }
		const uint8_t *q = p + 4, *e = p + len;
		std::string name;
		uint64_t modOff = 0, modSize = 0;
		bool haveOff = false, haveSize = false;
		while (q + 6 <= e && memcmp(q, "ENDT", 4) != 0) {
			unsigned vlen = q[4] | q[5] << 8;
			const uint8_t *v = q + 6;
			if (v + vlen > e) { error = "function field runs past its entry"; return false; }
			if (!memcmp(q, "NAME", 4)) name.assign((const char *)v, strnlen((const char *)v, vlen));
			else if (!memcmp(q, "OFFT", 4) && vlen >= 24) { modOff = rd64(v + 16); haveOff = true; }
			else if (!memcmp(q, "MDSZ", 4) && vlen >= 8) { modSize = rd64(v); haveSize = true; }
			q = v + vlen;
		}
		p = e;
		if (name.empty()) { error = "function entry without a name"; return false; }
		if (!haveOff || (haveSize && !modSize)) continue;
		if (modOff >= bcLen || (haveSize && modSize > bcLen - modOff)) { error = "function module outside the bitcode section"; return false; }
		entries.push_back({name, modOff, modSize, haveSize});
	}
	std::vector<Function> found;
	for (auto &en : entries) {
		if (!en.sized) {
			uint64_t next = bcLen;
			for (auto &o : entries)
				if (o.off > en.off && o.off < next) next = o.off;
			en.size = next - en.off;
		}
		const uint8_t *mod = b + bcOff + en.off;
		if ((!only || en.name == only) && en.size >= 4 && ((mod[0] == 0xde && mod[1] == 0xc0) || (mod[0] == 'B' && mod[1] == 'C'))) {
			std::vector<Function> here;
			if (!reflectModule(mod, (size_t)en.size, here, error)) { error = en.name + ": " + error; return false; }
			for (auto &f : here)
				if (f.name == en.name) found.push_back(f);
		}
	}
	out.insert(out.end(), found.begin(), found.end());
	return true;
}

// A line per fact, for tests and logs:  "fn k2 -> 6 (coreimage::sampler src:29{...}, ...)".
static inline std::string describe(const Type &t)
{
	std::string s = std::to_string(t.dataType);
	if (t.kind == Type::Struct) {
		s += " " + t.typeName + "{";
		for (size_t i = 0; i < t.members.size(); i++)
			s += (i ? ", " : "") + t.members[i].name + "@" + std::to_string(t.members[i].offset) + ":" + describe(*t.members[i].type);
		s += "}";
	} else if (t.kind == Type::Array) s += "[" + std::to_string(t.count) + " x " + describe(*t.element) + "]";
	else if (t.kind == Type::Pointer) s += "*" + describe(*t.element);
	else if (t.kind == Type::Texture) s += " " + t.textureKind + "<" + describe(*t.element) + "," + t.access + ">";
	return s;
}
static inline std::string describe(const Function &f)
{
	std::string s = "fn " + f.name;
	if (!f.stitchable) return s + " visible, no stitching information";
	s += " -> " + describe(f.returnType) + " (";
	for (size_t i = 0; i < f.arguments.size(); i++)
		s += (i ? "; " : "") + f.arguments[i].name + " type " + std::to_string(f.arguments[i].argType) + " = " + describe(f.arguments[i].type);
	return s + ")";
}

}   // namespace airreflect
