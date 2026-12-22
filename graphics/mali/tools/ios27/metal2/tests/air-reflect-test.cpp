// tools/ios27/metal2/tests/air-reflect-test.cpp: host test of AirReflect.h (run air-reflect-test.sh).
//   1. the hand-written module (air-reflect/good.ll, as bytes in air-reflect/fixtures.h) in both bitcode dialects gives exactly
//      the functions, return types, argument names, argument classes, data types, struct names, members and offsets below.
//      The expected values are what a real Metal device reports for functions of these signatures (returnType / arguments of
//      MTLFunction, read on a Mac for the same declarations), so a change of a number here is a change of what Core Image sees.
//   2. the same module inside a library container (one, several functions, the universal wrapper), whole and by name
//   3. broken inputs are refused with the reason: a wrong tag in each place the reader trusts one
//   4. no prefix and no single damaged byte of the module makes the reader crash or hang (run under the sanitizers by the script)
//   5. with file arguments: prints what it reads from them (a .metallib or an AIR module), for use by hand
#include "../AirReflect.h"
#include "air-reflect/fixtures.h"
#include <cstdio>
#include <fstream>
#include <iterator>

using namespace airreflect;
static int failures = 0;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static const char *const expected[] = {
	"fn k1 -> 6 (s type 18 = 6; a type 18 = 3)",
	"fn k2 -> 6 (src type 29 = 1 coreimage::sampler{t@0:58 texture_2d<3,sample>, s@8:59, m@16:15, e@80:6}; p type 18 = 4; "
	"q type 18 = 5; d type 29 = 1 coreimage::destination{c@0:4})",
	"fn w1 -> 4 (p type 18 = 4; n type 18 = 29; h type 18 = 19)",
	"fn t2 -> 61 (a type 18 = 6)",
	"fn v1 visible, no stitching information",
	"fn big -> 19 (o type 29 = 1 outer{i@0:2[2 x 1 inner{m@0:11, h@48:19, b@56:53}], u@128:33, s@132:37, us@134:41, c@136:45, "
	"uc@137:49, l@144:81, ul@152:85, iv@160:32, uv@176:35, bv@192:54, hm@200:24, f24@224:9, tr@256:58 texture_2d<16,read>, "
	"t3@264:58 texture_3d<3,write>, td@272:58 depth_2d<3,sample>, rm@280:60*11}; b type 18 = 53; p type 28 = 60*3; "
	"t type 2 = 58 texture_2d<3,sample>; s type 3 = 59)",
	"fn g -> 6 ( type 18 = 6;  type 18 = 3)",
};
static const size_t numExpected = sizeof expected / sizeof expected[0];

static void checkGood(const char *what, const unsigned char *data, size_t size)
{
	std::vector<Function> fns;
	std::string error;
	bool ok = reflectModule(data, size, fns, error);
	CHECK(ok, "%s: refused: %s", what, error.c_str());
	CHECK(fns.size() == numExpected, "%s: %zu functions, expected %zu", what, fns.size(), numExpected);
	for (size_t i = 0; i < fns.size() && i < numExpected; i++)
		CHECK(describe(fns[i]) == expected[i], "%s: function %zu is\n   %s\nexpected\n   %s", what, i, describe(fns[i]).c_str(), expected[i]);
	if (ok && fns.size() == numExpected) {   // the facts Core Image's check reads, once more without the text form
		const Function &k2 = fns[1];
		CHECK(k2.stitchable && k2.returnType.dataType == 6 && k2.arguments.size() == 4, "%s: k2 is not float4 of 4 arguments", what);
		CHECK(k2.arguments[0].argType == ArgStruct && k2.arguments[0].type.typeName == "coreimage::sampler" &&
		      k2.arguments[0].type.members.size() == 4 && k2.arguments[0].type.members[2].type->dataType == 15, "%s: k2's sampler", what);
		CHECK(!fns[4].stitchable && fns[4].arguments.empty(), "%s: v1 must report nothing", what);
		CHECK(fns[3].returnType.kind == Type::Void && fns[3].returnType.dataType == DTVoid, "%s: t2 returns nothing", what);
	}
}

// a library container around modules: header, function list of tagged fields, the modules
// sizeMode: 0 MDSZ as the compiler writes it, 1 no MDSZ field at all, 2 an MDSZ of 0 (an entry with no module)
static std::vector<unsigned char> container(const std::vector<std::pair<std::string, std::vector<unsigned char>>> &fns,
                                            const std::vector<int> &sizeMode = {})
{
	auto p32 = [](std::vector<unsigned char> &v, uint32_t x) { for (int i = 0; i < 4; i++) v.push_back((unsigned char)(x >> (8 * i))); };
	auto p64 = [](std::vector<unsigned char> &v, uint64_t x) { for (int i = 0; i < 8; i++) v.push_back((unsigned char)(x >> (8 * i))); };
	auto tag = [](std::vector<unsigned char> &v, const char *t, size_t len) { v.insert(v.end(), t, t + 4); v.push_back((unsigned char)len);
		v.push_back((unsigned char)(len >> 8)); };
	std::vector<unsigned char> list, code;
	p32(list, (uint32_t)fns.size());
	for (size_t fi = 0; fi < fns.size(); fi++) {
		auto &f = fns[fi];
		int mode = fi < sizeMode.size() ? sizeMode[fi] : 0;
		std::vector<unsigned char> e;
		tag(e, "NAME", f.first.size() + 1); e.insert(e.end(), f.first.begin(), f.first.end()); e.push_back(0);
		tag(e, "TYPE", 1); e.push_back(4);
		tag(e, "OFFT", 24); p64(e, 0); p64(e, 0); p64(e, code.size());
		if (mode == 0) { tag(e, "MDSZ", 8); p64(e, f.second.size()); }
		if (mode == 2) { tag(e, "MDSZ", 8); p64(e, 0); }
		e.insert(e.end(), {'E', 'N', 'D', 'T'});
		p32(list, (uint32_t)e.size() + 4);
		list.insert(list.end(), e.begin(), e.end());
		if (mode != 2) code.insert(code.end(), f.second.begin(), f.second.end());
	}
	std::vector<unsigned char> lib(0x58, 0);
	memcpy(lib.data(), "MTLB", 4);
	uint64_t funcs = 0x58, bc = funcs + list.size(), total = bc + code.size();
	memcpy(lib.data() + 0x10, &total, 8); memcpy(lib.data() + 0x18, &funcs, 8);
	uint64_t listSize = list.size(), codeSize = code.size();
	memcpy(lib.data() + 0x20, &listSize, 8); memcpy(lib.data() + 0x48, &bc, 8); memcpy(lib.data() + 0x50, &codeSize, 8);
	lib.insert(lib.end(), list.begin(), list.end());
	lib.insert(lib.end(), code.begin(), code.end());
	return lib;
}

static void checkContainer()
{
	std::vector<unsigned char> good(fx_good, fx_good + sizeof fx_good), typed(fx_good_typed, fx_good_typed + sizeof fx_good_typed);
	// as the compiler does it: one entry per function, each with its module (here the same module under three names)
	auto lib = container({{"k1", good}, {"k2", typed}, {"v1", good}, {"nosuch", good}});
	std::vector<Function> fns;
	std::string error;
	CHECK(reflectLibrary(lib.data(), lib.size(), fns, error), "library refused: %s", error.c_str());
	CHECK(fns.size() == 3, "library: %zu functions, expected k1 k2 v1", fns.size());
	if (fns.size() == 3) {
		CHECK(describe(fns[0]) == expected[0] && describe(fns[1]) == expected[1] && describe(fns[2]) == expected[4], "library: wrong functions");
	}
	fns.clear();
	CHECK(reflectLibrary(lib.data(), lib.size(), fns, error, "k2") && fns.size() == 1 && describe(fns[0]) == expected[1], "library by name: k2");
	fns.clear();
	CHECK(reflectLibrary(lib.data(), lib.size(), fns, error, "absent") && fns.empty(), "library by name: a name that is not there");
	fns.clear();
	CHECK(reflectLibrary(fx_good, sizeof fx_good, fns, error, "w1") && fns.size() == 1 && describe(fns[0]) == expected[2], "bare module by name");
	// the universal wrapper: a slice that is not a library, then the library
	std::vector<unsigned char> fat = {0xca, 0xfe, 0xba, 0xbe, 0, 0, 0, 2};
	auto be32 = [&](uint32_t x) { for (int i = 3; i >= 0; i--) fat.push_back((unsigned char)(x >> (8 * i))); };
	uint32_t at = 8 + 2 * 20;
	be32(1); be32(2); be32(at); be32(16); be32(0);
	be32(3); be32(4); be32(at + 16); be32((uint32_t)lib.size()); be32(0);
	fat.insert(fat.end(), 16, 0x55);
	fat.insert(fat.end(), lib.begin(), lib.end());
	fns.clear();
	CHECK(reflectLibrary(fat.data(), fat.size(), fns, error) && fns.size() == 3, "universal wrapper: %s", error.c_str());
	// a library written without MDSZ: each module runs to the next one's offset, the last to the section's end
	auto nosize = container({{"k1", good}, {"k2", typed}, {"v1", good}, {"nosuch", good}}, {1, 1, 1, 1});
	fns.clear();
	CHECK(reflectLibrary(nosize.data(), nosize.size(), fns, error) && fns.size() == 3 && describe(fns[1]) == expected[1],
	      "library without MDSZ: %zu functions (%s)", fns.size(), error.c_str());
	// an entry with an MDSZ of 0 has no module: passed over, the others still read
	auto zero = container({{"k1", good}, {"gone", good}, {"k2", typed}, {"v1", good}}, {0, 2, 0, 0});
	fns.clear();
	CHECK(reflectLibrary(zero.data(), zero.size(), fns, error) && fns.size() == 3 && describe(fns[0]) == expected[0] &&
	      describe(fns[1]) == expected[1] && describe(fns[2]) == expected[4],
	      "library with an MDSZ of 0: %zu functions (%s)", fns.size(), error.c_str());
	// damage: an entry whose module lies outside the bitcode section, a list longer than the file
	auto bad = lib;
	bad[0x50] = 1; bad[0x51] = 0;
	fns.clear();
	CHECK(!reflectLibrary(bad.data(), bad.size(), fns, error) && error.find("outside the bitcode section") != std::string::npos,
	      "module outside the section was not refused (%s)", error.c_str());
	for (size_t n = 0; n < lib.size(); n += 7) { fns.clear(); reflectLibrary(lib.data(), n, fns, error); }
}

// replaces a metadata string in the module's bytes by one of the same length (metadata strings are stored as plain bytes)
static std::vector<unsigned char> withString(const unsigned char *data, size_t size, const char *from, const char *to, int *count)
{
	std::vector<unsigned char> v(data, data + size);
	size_t n = strlen(from);
	*count = 0;
	for (size_t i = 0; i + n <= v.size(); i++)
		if (!memcmp(v.data() + i, from, n)) { memcpy(v.data() + i, to, n); (*count)++; }
	return v;
}

static void checkBroken(const char *what, const unsigned char *data, size_t size)
{
	static const struct { const char *from, *to, *error; } cases[] = {
		{"air.stitching_argument", "air.stitching_argumenX", "k1: argument 0 is not a stitching argument"},
		{"air.stitching_info", "air.stitching_infX", "k1: fourth operand is not stitching information"},
		{"air.stitching_type", "air.stitching_typX", "stitching type without its tag"},
		{"air.record_field", "air.record_fielX", "struct coreimage::sampler: field 0 is not a record field"},
		{"air.float_type", "air.floaX_type", "type description air.floaX_type is not known"},
		{"air.sampler_type", "air.samplerXtype", "type description air.samplerXtype is not known"},
		{"air.texture_2d_type", "air.texture_2d_typX", "type description air.texture_2d_typX is not known"},
		{"air.vector_type", "bir.vector_type", "type description without a name"},
	};
	for (auto &c : cases) {
		int count = 0;
		auto v = withString(data, size, c.from, c.to, &count);
		std::vector<Function> fns;
		std::string error;
		bool ok = reflectModule(v.data(), v.size(), fns, error);
		CHECK(count == 1, "%s: \"%s\" is in the module %d times, the test expects once", what, c.from, count);
		CHECK(!ok && error == c.error, "%s: with %s the reader said %s \"%s\", expected the refusal \"%s\"", what, c.to, ok ? "yes" : "no",
		      error.c_str(), c.error);
		CHECK(fns.empty(), "%s: a refused module must add no functions", what);
	}
	std::vector<Function> fns;
	std::string error;
	CHECK(!reflectModule("MTLBxxxxxxxxxxxxxxxxxxxxxxxxxxxx", 32, fns, error) && error == "not LLVM bitcode", "not bitcode: %s", error.c_str());
	CHECK(!reflectModule(nullptr, 0, fns, error), "null data");
}

static void checkDamage(const char *what, const unsigned char *data, size_t size)
{
	unsigned refusedShort = 0, read = 0;
	for (size_t n = 0; n < size; n++) {   // every prefix
		std::vector<unsigned char> v(data, data + n);   // its own allocation: a read past the end is a sanitizer report
		std::vector<Function> fns;
		std::string error;
		if (!reflectModule(v.data(), v.size(), fns, error)) refusedShort++;
	}
	CHECK(refusedShort >= size - 64, "%s: only %u of %zu prefixes were refused", what, refusedShort, size);
	std::vector<unsigned char> v(data, data + size);
	for (size_t i = 0; i < size; i++) {   // every byte damaged, three ways
		for (unsigned char x : {(unsigned char)0xff, (unsigned char)0x01, (unsigned char)0x80}) {
			unsigned char keep = v[i];
			v[i] ^= x;
			std::vector<Function> fns;
			std::string error;
			if (reflectModule(v.data(), v.size(), fns, error)) read++;
			v[i] = keep;
		}
	}
	printf("%s: %zu prefixes (%u refused), %zu damaged copies (%u still read), no crash\n", what, size, refusedShort, size * 3, read);
}

int main(int argc, char **argv)
{
	if (argc > 1) {
		int rc = 0;
		for (int i = 1; i < argc; i++) {
			std::ifstream f(argv[i], std::ios::binary);
			std::vector<char> d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
			std::vector<Function> fns;
			std::string error;
			if (!reflectLibrary(d.data(), d.size(), fns, error)) { printf("%s: refused: %s\n", argv[i], error.c_str()); rc = 1; continue; }
			for (auto &fn : fns) printf("%s\n", describe(fn).c_str());
		}
		return rc;
	}
	checkGood("current bitcode", fx_good, sizeof fx_good);
	checkGood("the Metal compiler's bitcode", fx_good_typed, sizeof fx_good_typed);
	checkContainer();
	checkBroken("current bitcode", fx_good, sizeof fx_good);
	checkBroken("the Metal compiler's bitcode", fx_good_typed, sizeof fx_good_typed);
	checkDamage("current bitcode", fx_good, sizeof fx_good);
	checkDamage("the Metal compiler's bitcode", fx_good_typed, sizeof fx_good_typed);
	if (failures) { printf("air-reflect-test: %d FAILED\n", failures); return 1; }
	printf("air-reflect-test: reflection of %zu functions x 2 dialects, containers, 16 refusals: all as expected\n", numExpected);
	return 0;
}
