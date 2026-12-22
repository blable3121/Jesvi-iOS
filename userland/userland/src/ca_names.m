/* ca_names FILE [MS]: CoreAnimation asked for the render pipelines FILE names, one a line, as it makes them itself.
 *
 * CoreAnimation makes a pipeline the first time a picture needs it, and many of them on the drawing thread: a glass
 * background's took half a second there, with the whole screen standing still. shaders.pack holds the ones made ahead
 * (graphics/mali/tools/ios27/metal2/pack-shaders.py), from the journals of what phones were seen to ask; this asks for
 * the ones nobody has met yet. QuartzCore has a function of its own for it, by name (MetalContext::compile_shader), and
 * the constants and formats it derives from the name are what the journal has to hold: they go to the log
 * (MM_JOURNAL=1), and nothing is compiled (MM_JOURNAL_ONLY=1). MS: a pause between two, for whoever reads the log.
 *
 * The renderer's context and its table of functions are private: the function is looked at before it is called, and a
 * QuartzCore that keeps them elsewhere gets a line and nothing else. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <dlfcn.h>
#include <ptrauth.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* (without the signature's bits, where the processor signs pointers) */
#define BARE(p) ((uintptr_t)(p) & 0x00007fffffffffffull)

enum { RENDERER_PRIVATE = 8, PRIVATE_CONTEXT = 24, COMPILE_SHADER = 0xb8 };

typedef bool (*compile_shader_t)(void *context, const char *name);

static compile_shader_t
compile_shader_of(void *context)
{
	const uintptr_t *table = (const uintptr_t *)BARE(*(const uintptr_t *)context);
	const uintptr_t function = BARE(table[COMPILE_SHADER / sizeof(uintptr_t)]);
	Dl_info in = {0};
	if (!dladdr((const void *)function, &in) || !in.dli_fname || !strstr(in.dli_fname, "/QuartzCore"))
		return NULL;
	return (compile_shader_t)ptrauth_sign_unauthenticated((void *)function, ptrauth_key_function_pointer, 0);
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		if (argc < 2) {
			fprintf(stderr, "usage: ca_names FILE [MS]\n");
			return 2;
		}
		setenv("MM_JOURNAL", "1", 1);
		setenv("MM_JOURNAL_ONLY", "1", 1);
		NSString *text = [NSString stringWithContentsOfFile:@(argv[1]) encoding:NSUTF8StringEncoding error:nil];
		const unsigned pause = argc > 2 ? (unsigned)atoi(argv[2]) : 0;
		if (!text.length) {
			fprintf(stderr, "ca_names: nothing in %s\n", argv[1]);
			return 1;
		}
		id<MTLDevice> device = MTLCreateSystemDefaultDevice();
		MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
		                                                                             width:64 height:64 mipmapped:NO];
		d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
		id<MTLTexture> texture = [device newTextureWithDescriptor:d];
		CARenderer *renderer = texture ? [CARenderer rendererWithMTLTexture:texture options:nil] : nil;
		void *priv = renderer ? *(void **)((char *)(__bridge void *)renderer + RENDERER_PRIVATE) : NULL;
		void *context = priv ? *(void **)((char *)priv + PRIVATE_CONTEXT) : NULL;
		compile_shader_t compile_shader = context ? compile_shader_of(context) : NULL;
		if (!compile_shader) {
			fprintf(stderr, "ca_names: no context of CoreAnimation's to ask (device %p, renderer %p, context %p)\n",
			        (__bridge void *)device, (__bridge void *)renderer, context);
			return 1;
		}
		unsigned asked = 0;
		for (NSString *line in [text componentsSeparatedByString:@"\n"]) {
			@autoreleasepool {
				if (!line.length || [line hasPrefix:@"#"])
					continue;
				compile_shader(context, line.UTF8String);
				if (++asked % 100 == 0)
					fprintf(stderr, "ca_names: %u asked\n", asked);
				if (pause)
					usleep(pause * 1000);
			}
		}
		fprintf(stderr, "ca_names: done, %u asked\n", asked);
	}
	return 0;
}
