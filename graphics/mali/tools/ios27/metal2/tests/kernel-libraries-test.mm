// tools/ios27/metal2/tests/kernel-libraries-test.mm: KernelLibraries.h against a real Metal stack (macOS only; run
// kernel-libraries-test.sh). The Mac's own device stands in for our frontend's classes:
//   1. reference: sample.metal compiled by the device; every function's -returnType / -arguments written out as text
//   2. NBKInstall() on the device's, library's and function's classes; the same source again now goes: language front end ->
//      .metallib bytes -> the device's newLibraryWithData: -> function objects that answer from AirReflect. The text must be
//      the same as the reference, property by property (data types, argument classes, names, struct names, members, offsets,
//      arrays, textures, pointers).
//   3. a stitched library g(a, b) = k1(k1(a, b), b) of functions from that library, through both selectors, gives a library with
//      g: float4 of (float4, float), arguments without names; and a compute-free check that functions from elsewhere are refused.
#import <Metal/Metal.h>
#include <atomic>
#include <unistd.h>
#import "../KernelLibraries.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
static NSUInteger num(id o, NSString *sel) { SEL s = NSSelectorFromString(sel); return [o respondsToSelector:s] ? ((NSUInteger(*)(id, SEL))objc_msgSend)(o, s) : 999999; }
static id obj(id o, NSString *sel) { SEL s = NSSelectorFromString(sel); return [o respondsToSelector:s] ? ((id(*)(id, SEL))objc_msgSend)(o, s) : nil; }

static void typeLine(NSMutableString *out, id t, int depth)
{
	if (!t) { [out appendString:@"nil"]; return; }
	NSUInteger dt = num(t, @"dataType");
	[out appendFormat:@"%lu", (unsigned long)dt];
	if (dt == MTLDataTypeStruct) {
		[out appendFormat:@" %@{", obj(t, @"typeName")];
		for (id m in obj(t, @"members")) {
			[out appendFormat:@"%@@%lu:%lu", obj(m, @"name"), (unsigned long)num(m, @"offset"), (unsigned long)num(m, @"dataType")];
			id sub = obj(m, @"structType") ?: obj(m, @"arrayType") ?: obj(m, @"textureReferenceType") ?: obj(m, @"pointerType");
			if (sub && depth < 6) { [out appendString:@"<"]; typeLine(out, sub, depth + 1); [out appendString:@">"]; }
			[out appendString:@", "];
		}
		[out appendString:@"}"];
	} else if (dt == MTLDataTypeArray) {
		// length and element type only: for an array of structs the device's own object gives a stride and an element struct that
		// say nothing (16, no name, no members); ours gives the real ones, checked separately below
		[out appendFormat:@"[%lu x %lu]", (unsigned long)num(t, @"arrayLength"), (unsigned long)num(t, @"elementType")];
	} else if (dt == MTLDataTypeTexture) {
		[out appendFormat:@" tex(texel %lu type %lu access %lu depth %lu)", (unsigned long)num(t, @"textureDataType"), (unsigned long)num(t, @"textureType"),
			(unsigned long)num(t, @"access"), (unsigned long)num(t, @"isDepthTexture")];
	} else if (dt == MTLDataTypePointer) {
		[out appendFormat:@" ptr(elem %lu align %lu size %lu)", (unsigned long)num(t, @"elementType"), (unsigned long)num(t, @"alignment"), (unsigned long)num(t, @"dataSize")];
	}
}
static NSString *functionText(id<MTLFunction> f)
{
	NSMutableString *out = [NSMutableString stringWithFormat:@"%@ functionType %lu returns ", f.name, (unsigned long)f.functionType];
	typeLine(out, obj(f, @"returnType"), 0);
	NSArray *args = obj(f, @"arguments");
	[out appendFormat:@" args %lu:", (unsigned long)args.count];
	for (id a in args) {
		[out appendFormat:@"\n   %@ type %lu index %lu access %lu active %lu arrayLength %lu = ", obj(a, @"name"), (unsigned long)num(a, @"type"), (unsigned long)num(a, @"index"),
			(unsigned long)num(a, @"access"), (unsigned long)num(a, @"isActive"), (unsigned long)num(a, @"arrayLength")];
		typeLine(out, obj(a, @"dataTypeDescription"), 0);
	}
	return out;
}
static void logger(NSString *line) { if (getenv("V")) printf("   %s\n", line.UTF8String); }

int main(int argc, char **argv)
{
	@autoreleasepool {
		setvbuf(stdout, NULL, _IONBF, 0);
		if (argc < 2) { printf("usage: kernel-libraries-test sample.metal\n"); return 2; }
		id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
		if (!dev) { printf("kernel-libraries-test: no Metal device here: skipped\n"); return 0; }
		NSString *src = [NSString stringWithContentsOfFile:@(argv[1]) encoding:NSUTF8StringEncoding error:nil];
		NSError *err = nil;
		id<MTLLibrary> ref = [dev newLibraryWithSource:src options:nil error:&err];
		if (!ref) { printf("FAIL: the device does not compile %s: %s\n", argv[1], err.description.UTF8String); return 1; }
		NSArray *names = [ref.functionNames sortedArrayUsingSelector:@selector(compare:)];
		NSMutableDictionary *want = [NSMutableDictionary dictionary];
		id<MTLFunction> refK1 = nil;
		for (NSString *n in names) { id<MTLFunction> f = [ref newFunctionWithName:n]; want[n] = functionText(f); if ([n isEqual:@"k1"]) refK1 = f; }
		Class fc = [(id)refK1 class];
		CHECK(NBKInstall([(id)dev class], [(id)ref class], fc, logger), "NBKInstall refused");

		id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
		CHECK(lib != nil, "source library after install: %s", err.description.UTF8String);
		CHECK(NBKSourceOf(lib).data.length > 0 && NBKSourceOf(lib).frontEndLibrary, "the library has no source attached");
		unsigned same = 0;
		for (NSString *n in names) {
			id<MTLFunction> f = [lib newFunctionWithName:n];
			NSString *got = functionText(f);
			id rt = obj(f, @"returnType");
			CHECK(!rt || [rt isKindOfClass:[NBKType class]] || [rt isKindOfClass:[NBKStructType class]], "%s: returnType is not ours (%s)", n.UTF8String, class_getName([rt class]));
			if ([got isEqual:want[n]]) same++;
			else CHECK(false, "%s differs.\n  device:\n%s\n  ours:\n%s", n.UTF8String, [want[n] UTF8String], got.UTF8String);
			if (getenv("V")) printf("%s\n", got.UTF8String);
		}
		{   // the array of structs inside big's first argument, which the text above leaves out
			id o = [obj([lib newFunctionWithName:@"big"], @"arguments") firstObject];
			MTLStructMember *i = [(MTLStructType *)obj(o, @"dataTypeDescription") memberByName:@"i"];
			CHECK(i.arrayType.arrayLength == 2 && i.arrayType.stride == 64 && i.arrayType.elementStructType.members.count == 3 &&
			      [i.arrayType.elementStructType.members[1].name isEqual:@"h"] && i.arrayType.elementStructType.members[1].offset == 48,
			      "the array of structs in big's argument o");
		}
		// a function made before the install (no source known) says nothing, and is refused as a stitching input
		CHECK(obj(refK1, @"returnType") == nil && [obj(refK1, @"arguments") count] == 0, "a function without a known source must say nothing");

		id<MTLFunction> k1 = [lib newFunctionWithName:@"k1"];
		MTLFunctionStitchingInputNode *in0 = [[MTLFunctionStitchingInputNode alloc] initWithArgumentIndex:0];
		MTLFunctionStitchingInputNode *in1 = [[MTLFunctionStitchingInputNode alloc] initWithArgumentIndex:1];
		MTLFunctionStitchingFunctionNode *n0 = [[MTLFunctionStitchingFunctionNode alloc] initWithName:@"k1" arguments:@[in0, in1] controlDependencies:@[]];
		MTLFunctionStitchingFunctionNode *n1 = [[MTLFunctionStitchingFunctionNode alloc] initWithName:@"k1" arguments:@[n0, in1] controlDependencies:@[]];
		MTLFunctionStitchingGraph *g = [[MTLFunctionStitchingGraph alloc] initWithFunctionName:@"g" nodes:@[n0] outputNode:n1 attributes:@[]];
		MTLStitchedLibraryDescriptor *d = [MTLStitchedLibraryDescriptor new];
		d.functions = @[k1]; d.functionGraphs = @[g];
		NSString *wantG = @"g functionType 5 returns 6 args 2:\n    type 18 index 0 access 0 active 0 arrayLength 0 = 6\n    type 18 index 0 access 0 active 0 arrayLength 0 = 3";
		unsigned stitched = 0;
		for (NSString *selName in @[@"newLibraryWithStitchedDescriptor:error:", @"newLibraryWithDescriptor:error:"]) {
			SEL sel = NSSelectorFromString(selName);
			if (![dev respondsToSelector:sel]) { printf("   (the device has no %s)\n", selName.UTF8String); continue; }
			err = nil;
			id<MTLLibrary> sl = ((id(*)(id, SEL, id, NSError **))objc_msgSend)(dev, sel, d, &err);
			CHECK(sl != nil, "%s: %s", selName.UTF8String, err.description.UTF8String);
			if (!sl) continue;
			CHECK([sl.functionNames isEqual:@[@"g"]], "%s: functions %s", selName.UTF8String, sl.functionNames.description.UTF8String);
			id<MTLFunction> gf = [sl newFunctionWithName:@"g"];
			NSString *got = functionText(gf);
			CHECK([got isEqual:wantG], "%s: g is\n%s\nexpected\n%s", selName.UTF8String, got.UTF8String, wantG.UTF8String);
			CHECK([obj(gf, @"returnType") isKindOfClass:[NBKType class]], "%s: g's returnType is not ours", selName.UTF8String);
			// what was stitched is itself a function the front end can stitch again
			MTLFunctionStitchingFunctionNode *m0 = [[MTLFunctionStitchingFunctionNode alloc] initWithName:@"g" arguments:@[in0, in1] controlDependencies:@[]];
			MTLStitchedLibraryDescriptor *d2 = [MTLStitchedLibraryDescriptor new];
			d2.functions = @[gf]; d2.functionGraphs = @[[[MTLFunctionStitchingGraph alloc] initWithFunctionName:@"h" nodes:@[] outputNode:m0 attributes:@[]]];
			id<MTLLibrary> sl2 = ((id(*)(id, SEL, id, NSError **))objc_msgSend)(dev, sel, d2, &err);
			CHECK(sl2 && [sl2.functionNames isEqual:@[@"h"]], "%s: stitching a stitched function: %s", selName.UTF8String, err.description.UTF8String);
			stitched++;
		}
		CHECK(stitched >= 1, "no stitched library was made");
		MTLStitchedLibraryDescriptor *bad = [MTLStitchedLibraryDescriptor new];
		bad.functions = @[refK1]; bad.functionGraphs = @[g];
		err = nil;
		id none = [dev newLibraryWithStitchedDescriptor:bad error:&err];
		CHECK(none == nil && [err.localizedDescription containsString:@"not from a library this device made"], "a function from elsewhere: %s", err.description.UTF8String);
		// the switch's value: a list of processes, as in mtl2-clients
		CHECK(!NBKListed(NULL, "SBRendererService") && !NBKListed("", "SBRendererService") && !NBKListed("1", "SBRendererService"), "no value, an empty one, or \"1\" names no process");
		CHECK(NBKListed("SBRendererService PosterBoard", "SBRendererService") && NBKListed("SBRendererService PosterBoard", "PosterBoard") &&
		      !NBKListed("SBRendererService PosterBoard", "backboardd"), "a list of two names");
		CHECK(NBKListed("*", "backboardd") && NBKListed("* -backboardd", "PosterBoard") && !NBKListed("* -backboardd", "backboardd") && NBKListed("*Poster*", "CollectionsPoster"), "patterns and exclusions");
		if (failures) { printf("kernel-libraries-test: %d FAILED\n", failures); return 1; }
		printf("kernel-libraries-test: %u functions answer as the device's own, %u stitched selectors, refusals and the switch's list: all as expected (%s)\n", same, stitched, dev.name.UTF8String);
	}
	return 0;
}
