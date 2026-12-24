# mali-metal: the native Metal driver for the Mali-G72 (M0), and its host tests.
#
#   make test        build the encoder, the object skeleton and the tests against a host build of the PanVK pin's Mesa
#                    (tools/mesa-host.sh makes it under out/mesa; MESA_OUT= points elsewhere) and run them: the job
#                    chains of a clear pass and of a textured draw, generated into the fake GPU's address space and
#                    decoded by Mesa's pandecode, plus the structural checks and their mutation twins (tests/)
#                    (tests/test_drm.c: the phone backend, src/drm_gpu.c, against a stand-in starbite-drm kernel)
#   make mmtest      the phone's test program on the host (fake GPU, and the reference picture)
#   make abi         only the object layer and the check that every mmd_* has the type of its nmb_* (no Mesa needed)
#   make clean       out/host (the Mesa build stays; rm -rf out/mesa removes it)
#
# Mesa is not in this tree: tools/mesa-host.sh fetches the release tarball the bundle build pins
# (tools/ios27/metal/mk-panvk27.sh), checks its sha256 and applies the same patches.
CC        ?= cc
MESA_OUT  ?= out/mesa
# The GPU the encoder is built for: 6, the Mali-G72 (Bifrost, Scion's), or 9, the Mali-G77 (Valhall, a Note20 Ultra's).
ARCH      ?= 6
OUT        = out/host$(filter-out 6,$(ARCH))
MESA_CFLAGS = $(shell cat $(MESA_OUT)/mali-metal.cflags 2>/dev/null)
MESA_LIBS   = $(shell cat $(MESA_OUT)/mali-metal.libs 2>/dev/null)
# tests/test_loop_blocks.c calls the Bifrost compiler itself: its private headers (the source's and the generated ones)
MESA_BIFROST = $(foreach i,$(filter -I%/src/panfrost/compiler,$(shell cat $(MESA_OUT)/mali-metal.cflags 2>/dev/null)),$(i)/bifrost $(i)/bifrost/valhall)
# Mesa's headers are not -Wextra clean; our files are held to -Wall -Werror with what Mesa's own build turns off.
CFLAGS    ?= -O1 -g
override CFLAGS += -std=c11 -Wall -Werror -Wno-unused-function -DPAN_ARCH=$(ARCH) -Iinclude -Isrc
SAN       ?= address,undefined
ifneq ($(SAN),)
override CFLAGS += -fsanitize=$(SAN) -fno-omit-frame-pointer -fno-sanitize-recover=all
override LDFLAGS += -fsanitize=$(SAN)
endif
# On a Mac host, objects.c's __APPLE__ code (the background notification, MM_IDLE_HEAP) calls CoreFoundation.
ifeq ($(shell uname -s),Darwin)
override LDFLAGS += -framework CoreFoundation
endif

SRC   = src/encoder.c src/zs.c $(if $(filter 9,$(ARCH)),src/valhall.c) src/frame.c src/shaders.c src/convert.c src/air.c src/objects.c src/fake_gpu.c src/drm_gpu.c src/order.c src/gpu.c src/hakios_gpu.c tables/src/mmt_raster.c \
        tables/src/mmt_blend.c tables/src/mmt_format.c tables/src/mmt_sampler.c tables/src/mmt_depth.c tables/src/mmt_pass.c
TESTS = tests/main.c tests/decode.c tests/test_encoder.c tests/test_objects.c tests/test_queue.c tests/test_drm.c tests/test_hakios.c tests/test_replay.c tests/test_guard.c tests/test_m3.c tests/test_compute.c tests/test_visible.c tests/test_n5.c tests/test_n71.c tests/test_n8.c tests/test_n9.c tests/test_n10.c tests/test_n11.c tests/test_n11_xr.c tests/test_p5.c tests/test_pmerge.c tests/test_g1_conv.c tests/test_lazy.c tests/test_depth.c tests/test_depth_abi.c tests/test_msaa.c tests/test_msaa_abi.c tests/test_cube.c tests/test_swizzle.c tests/test_d32s8.c tests/test_array.c tests/test_afbc.c tests/test_loop_blocks.c tests/test_ra_livelist.c tests/test_position.c tests/test_clip.c
# The tests that read the Mali-G72's records word by word; the Mali-G77's are read by tests/test_valhall.c
TESTS_V6 = tests/test_encoder.c tests/test_n10.c tests/test_n5.c tests/test_n71.c tests/test_n8.c tests/test_depth.c tests/test_depth_abi.c tests/test_msaa.c tests/test_msaa_abi.c tests/test_compute.c tests/test_visible.c tests/test_cube.c tests/test_n11.c
ifeq ($(ARCH),9)
TESTS := $(filter-out $(TESTS_V6),$(TESTS)) tests/test_valhall.c
endif
GEN   = $(OUT)/gen
OBJS  = $(patsubst %.c,$(OUT)/%.o,$(SRC) $(TESTS)) $(OUT)/gen/stubs.o
BRIDGE = ../tools/ios27/metal2/bridge
INCS  = -I$(BRIDGE) -I$(GEN) -Itables/include
# starbite-drm's xf86drm.h (the phone's libdrm) ahead of any system libdrm; on the host the stand-in kernel of
# tests/test_drm.c answers its calls, with the "mmap offset" as the address as on iOS.
DRM   = ../tools/ios27/mesa-ios/starbite-drm
DRM_FLAGS = -I$(DRM) -DMM_DRM_MMAP_IS_ADDRESS=1

# a phone's own GPU under mmtest (--backend remote): remote/phone.c on the phone, remote/relay.py between
REMOTE = $(if $(filter 9,$(ARCH)),remote/remote_gpu.c)
MMTEST_OBJS = $(patsubst %.c,$(OUT)/%.o,$(SRC) $(REMOTE) mmtest/mmtest.c mmtest/depth.c mmtest/pictures.c mmtest/no_drm.c) $(OUT)/gen/stubs.o
PIPELINES_OBJS = $(patsubst %.c,$(OUT)/%.o,$(SRC) mmtest/pipelines.c mmtest/isolate.c mmtest/kernel_isolate.c \
	mmtest/no_drm.c tests/decode.c) $(OUT)/gen/stubs.o

.PHONY: tsan test abi mmtest pipelines clean
.DELETE_ON_ERROR:
.DEFAULT_GOAL := test

$(MESA_OUT)/mali-metal.cflags:
	@echo "mali-metal: no Mesa host build at $(MESA_OUT): run tools/mesa-host.sh first"; exit 1

# The ABI from the bridge's header: every nmb_* declared as mmd_* (a definition of another type does not compile)
# and a refusing stub for each one src/objects.c does not define, so a new nmb_* cannot be missed (tools/gen-stubs.py).
$(GEN)/.stamp: $(BRIDGE)/NativeMetalObjects.h src/objects.c tools/gen-stubs.py
	@mkdir -p $(GEN)
	python3 tools/gen-stubs.py $(BRIDGE)/NativeMetalObjects.h src/objects.c $(GEN)
	@touch $@
$(GEN)/mmd_abi.h $(GEN)/stubs.c $(GEN)/abi_check.c: $(GEN)/.stamp

# The test frame's Metal shaders (shaders/*.ll, AIR written by hand) as bitcode arrays: llvm-as, any LLVM >= 15.
# One name at a time: dash's `command -v a b ...` (make's /bin/sh on Debian) looks up only the first name.
LLVM_AS ?= $(shell for t in llvm-as llvm-as-19 llvm-as-18 llvm-as-17 llvm-as-16 llvm-as-15; do command -v $$t && break; done 2>/dev/null)
# shaders/llvm23/*.bc: the same four as Homebrew's llvm-as 23 writes them on the Mac mini (mk-mmtest.sh's), kept so the
# AIR reader is tested on what the phone's mmtest carries (LLVM 21 on add a module record, GUIDLIST, N1b of 9 December).
LLVM23 = shaders/llvm23/mm_tri_vs.bc shaders/llvm23/mm_tri_fs.bc shaders/llvm23/mm_tint_vs.bc shaders/llvm23/mm_tint_fs.bc
$(GEN)/mm_tri_air.h: shaders/mm_tri_vs.ll shaders/mm_tri_fs.ll shaders/mm_tint_vs.ll shaders/mm_tint_fs.ll shaders/mm_fc_fs.ll \
                    shaders/mm_mrt_fs.ll shaders/mm_fetch_fs.ll shaders/mm_tg_cs.ll shaders/mm_sample_cs.ll \
                    shaders/mm_texw_cs.ll shaders/mm_stitch_cs.ll shaders/mm_visible_fn.ll shaders/mm_ballot_cs.ll shaders/mm_scratch_cs.ll shaders/mm_sample1d_cs.ll shaders/mm_vid_vs.ll shaders/mm_np_fs.ll shaders/mm_sm_fs.ll shaders/mm_fcfold_fs.ll shaders/mm_devbuf_vs.ll shaders/mm_devbuf_fs.ll shaders/mm_devbuf_unused_fs.ll shaders/mm_fcscratch_fs.ll shaders/mm_txs_fs.ll shaders/mm_ctex_fs.ll shaders/mm_tex3_fs.ll shaders/mm_hole_vs.ll shaders/mm_tex3d_fs.ll shaders/mm_ahole_vs.ll shaders/mm_psiz_vs.ll shaders/mm_ptint_vs.ll shaders/mm_ptint_fs.ll shaders/mm_cube_fs.ll shaders/mm_texsz_cs.ll shaders/mm_linked_fs.ll shaders/mm_fnarg_fs.ll shaders/mm_custom_fn.ll shaders/mm_tile_cs.ll shaders/mm_fcvary_vs.ll shaders/mm_fcvary_fs.ll shaders/mm_vtex_vs.ll shaders/mm_clip_vs.ll shaders/mm_blur_fs.ll shaders/mm_glass_fs.ll shaders/mm_slots_cs.ll shaders/mm_samplers_cs.ll shaders/embed.py $(LLVM23)
	@mkdir -p $(GEN)
	@[ -n "$(LLVM_AS)" ] || { echo "mali-metal: no llvm-as (LLVM's assembler) for shaders/*.ll: install LLVM or set LLVM_AS="; exit 1; }
	$(LLVM_AS) shaders/mm_tri_vs.ll -o $(GEN)/mm_tri_vs.bc
	$(LLVM_AS) shaders/mm_tri_fs.ll -o $(GEN)/mm_tri_fs.bc
	$(LLVM_AS) shaders/mm_tint_vs.ll -o $(GEN)/mm_tint_vs.bc
	$(LLVM_AS) shaders/mm_tint_fs.ll -o $(GEN)/mm_tint_fs.bc
	$(LLVM_AS) shaders/mm_fc_fs.ll -o $(GEN)/mm_fc_fs.bc
	$(LLVM_AS) shaders/mm_mrt_fs.ll -o $(GEN)/mm_mrt_fs.bc
	$(LLVM_AS) shaders/mm_fetch_fs.ll -o $(GEN)/mm_fetch_fs.bc
	for k in mm_tg_cs mm_sample_cs mm_texw_cs mm_stitch_cs mm_visible_fn mm_ballot_cs mm_scratch_cs mm_sample1d_cs mm_vid_vs mm_np_fs mm_sm_fs mm_fcfold_fs mm_devbuf_vs mm_devbuf_fs mm_devbuf_unused_fs mm_fcscratch_fs mm_txs_fs mm_ctex_fs mm_tex3_fs mm_hole_vs mm_tex3d_fs mm_ahole_vs mm_psiz_vs mm_ptint_vs mm_ptint_fs mm_cube_fs mm_texsz_cs mm_linked_fs mm_fnarg_fs mm_custom_fn mm_tile_cs mm_fcvary_vs mm_fcvary_fs mm_vtex_vs mm_clip_vs mm_blur_fs mm_glass_fs mm_slots_cs mm_samplers_cs; do $(LLVM_AS) shaders/$$k.ll -o $(GEN)/$$k.bc || exit 1; done
	python3 shaders/embed.py $@ mm_tri_vs_bc=$(GEN)/mm_tri_vs.bc mm_tri_fs_bc=$(GEN)/mm_tri_fs.bc \
		mm_tint_vs_bc=$(GEN)/mm_tint_vs.bc mm_tint_fs_bc=$(GEN)/mm_tint_fs.bc mm_fc_fs_bc=$(GEN)/mm_fc_fs.bc \
		mm_mrt_fs_bc=$(GEN)/mm_mrt_fs.bc mm_fetch_fs_bc=$(GEN)/mm_fetch_fs.bc \
		mm_tg_cs_bc=$(GEN)/mm_tg_cs.bc mm_sample_cs_bc=$(GEN)/mm_sample_cs.bc mm_texw_cs_bc=$(GEN)/mm_texw_cs.bc \
		mm_stitch_cs_bc=$(GEN)/mm_stitch_cs.bc mm_visible_fn_bc=$(GEN)/mm_visible_fn.bc \
		mm_ballot_cs_bc=$(GEN)/mm_ballot_cs.bc \
		mm_scratch_cs_bc=$(GEN)/mm_scratch_cs.bc mm_sample1d_cs_bc=$(GEN)/mm_sample1d_cs.bc \
		mm_vid_vs_bc=$(GEN)/mm_vid_vs.bc mm_np_fs_bc=$(GEN)/mm_np_fs.bc mm_sm_fs_bc=$(GEN)/mm_sm_fs.bc mm_fcfold_fs_bc=$(GEN)/mm_fcfold_fs.bc mm_devbuf_vs_bc=$(GEN)/mm_devbuf_vs.bc mm_devbuf_fs_bc=$(GEN)/mm_devbuf_fs.bc mm_devbuf_unused_fs_bc=$(GEN)/mm_devbuf_unused_fs.bc mm_fcscratch_fs_bc=$(GEN)/mm_fcscratch_fs.bc mm_txs_fs_bc=$(GEN)/mm_txs_fs.bc mm_ctex_fs_bc=$(GEN)/mm_ctex_fs.bc mm_tex3_fs_bc=$(GEN)/mm_tex3_fs.bc mm_hole_vs_bc=$(GEN)/mm_hole_vs.bc mm_tex3d_fs_bc=$(GEN)/mm_tex3d_fs.bc mm_ahole_vs_bc=$(GEN)/mm_ahole_vs.bc mm_psiz_vs_bc=$(GEN)/mm_psiz_vs.bc mm_ptint_vs_bc=$(GEN)/mm_ptint_vs.bc mm_ptint_fs_bc=$(GEN)/mm_ptint_fs.bc mm_cube_fs_bc=$(GEN)/mm_cube_fs.bc mm_texsz_cs_bc=$(GEN)/mm_texsz_cs.bc mm_linked_fs_bc=$(GEN)/mm_linked_fs.bc mm_fnarg_fs_bc=$(GEN)/mm_fnarg_fs.bc mm_custom_fn_bc=$(GEN)/mm_custom_fn.bc mm_tile_cs_bc=$(GEN)/mm_tile_cs.bc mm_fcvary_vs_bc=$(GEN)/mm_fcvary_vs.bc mm_fcvary_fs_bc=$(GEN)/mm_fcvary_fs.bc \
		mm_vtex_vs_bc=$(GEN)/mm_vtex_vs.bc mm_clip_vs_bc=$(GEN)/mm_clip_vs.bc mm_blur_fs_bc=$(GEN)/mm_blur_fs.bc mm_glass_fs_bc=$(GEN)/mm_glass_fs.bc mm_slots_cs_bc=$(GEN)/mm_slots_cs.bc mm_samplers_cs_bc=$(GEN)/mm_samplers_cs.bc \
		mm_tri_vs_llvm23_bc=shaders/llvm23/mm_tri_vs.bc mm_tri_fs_llvm23_bc=shaders/llvm23/mm_tri_fs.bc \
		mm_tint_vs_llvm23_bc=shaders/llvm23/mm_tint_vs.bc mm_tint_fs_llvm23_bc=shaders/llvm23/mm_tint_fs.bc

$(OUT)/%.o: %.c src/mm_private.h src/zs.h src/ycbcr.h src/conv.h src/conv_body.h include/mali_metal.h tests/mm_test.h tests/cache_golden.h $(GEN)/mmd_abi.h $(GEN)/mm_tri_air.h $(MESA_OUT)/mali-metal.cflags
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(DRM_FLAGS) $(MESA_CFLAGS) $(INCS) $(OBJ_INCS) -c $< -o $@

# The words between the front end and the encoder are v6's records on either chip (src/zs.c; mmt_raster.c's viewport)
$(OUT)/src/zs.o $(OUT)/tables/src/mmt_depth.o $(OUT)/tables/src/mmt_raster.o: CFLAGS += -UPAN_ARCH -DPAN_ARCH=6
$(OUT)/tests/test_loop_blocks.o: OBJ_INCS = $(MESA_BIFROST)
$(OUT)/tests/test_ra_livelist.o: OBJ_INCS = $(MESA_BIFROST)

$(OUT)/gen/stubs.o: $(GEN)/stubs.c include/mali_metal.h
	$(CC) $(CFLAGS) $(INCS) -c $< -o $@

$(OUT)/mali_metal_test: $(OBJS)
	$(CC) $(LDFLAGS) $(OBJS) $(MESA_LIBS) -lstdc++ -o $@

test: $(OUT)/mali_metal_test
	$(OUT)/mali_metal_test

# The same test program under ThreadSanitizer, built apart in out/tsan (the queue's submit and completion threads, the
# handlers on them, release from them: docs/ios27/NATIVE-METAL.md). GCC's -Wtsan (atomic_thread_fence) and the
# format-truncation warnings TSan's -O1 build brings up are off where the compiler has them.
TSAN_WNO = $(foreach w,-Wno-tsan -Wno-format-truncation,$(shell $(CC) -Werror $(w) -E -x c /dev/null >/dev/null 2>&1 && echo $(w)))
tsan:
	$(MAKE) SAN=thread OUT=out/tsan CFLAGS="-O1 -g $(TSAN_WNO)" out/tsan/mali_metal_test
	if command -v setarch >/dev/null 2>&1; then setarch $$(uname -m) -R out/tsan/mali_metal_test; else out/tsan/mali_metal_test; fi

# mmtest (the phone's M1 test) on the host: --backend fake (encodes, nothing executes) and --reference (the CPU's
# picture the phone's must equal). The phone's build: tools/ios27/metal2/mk-mmtest.sh.
$(OUT)/bin/mmtest: $(MMTEST_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $(MMTEST_OBJS) $(MESA_LIBS) -lstdc++ -o $@

mmtest: $(OUT)/bin/mmtest
	$(OUT)/bin/mmtest --backend fake device
	$(OUT)/bin/mmtest --backend fake clear 256 128 0.25 0.5 0.75 1
	$(OUT)/bin/mmtest --backend fake triangle 256 128
	$(OUT)/bin/mmtest --backend fake --hole triangle 256 128
	MM_DEPTH=1 $(OUT)/bin/mmtest --backend fake depth 128 64
	$(OUT)/bin/mmtest --backend fake depth 128 64; test $$? -eq 3
	MM_MSAA=1 $(OUT)/bin/mmtest --backend fake pictures
	$(OUT)/bin/mmtest --reference triangle 256 128 $(OUT)/mmtest-tri-reference.bgra
	! $(OUT)/bin/mmtest device 2>/dev/null

# mm-pipelines (mmtest/pipelines.c): a pipeline journal made again through mali-metal with the library it names. The
# check here: the built-in functions and tests/pipelines-sample.log (a built line, its repeat, a refused one, a bad one;
# seven texture shapes of N7.1's console: BGR5A1 and an extended-range one held as RGBA16Float mipmapped, a memoryless
# one made, a 1D LUT, RGBA8Uint, whose mipmaps refuse, one from a heap and one over a buffer's bytes); and with
# MM_PIPELINES_DRAW=1 the built pipeline drawn once, its job chains through pandecode; with MM_PIPELINES_FRAME=1 a
# first frame of it: the chain's five levels and the IOSurface drawable in one command buffer, scheduled after the last.
$(OUT)/bin/mm-pipelines: $(PIPELINES_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $(PIPELINES_OBJS) $(MESA_LIBS) -lstdc++ -o $@

pipelines: $(OUT)/bin/mm-pipelines
	$(OUT)/bin/mm-pipelines builtin
	$(OUT)/bin/mm-pipelines builtin tests/pipelines-sample.log > $(OUT)/pipelines-sample.out; test $$? -eq 1
	grep -q '4 R lines, 3 distinct pipelines: 1 built, 1 refused, 0 failed, 1 unreadable lines' $(OUT)/pipelines-sample.out
	grep -q 'mali-metal agrees on 2 of 2' $(OUT)/pipelines-sample.out
	grep -q '1 x mali-metal: not supported: .*depth' $(OUT)/pipelines-sample.out
	grep -q '7 texture shapes: 7 made, 0 not (failed or refused); mipmaps generated for 2, refused for 1' $(OUT)/pipelines-sample.out
	# 300 specialized names, the pipeline naming the 300th built: a table of 256 dropped every later one, and with them
	# every Liquid Glass pipeline of the warm shader cache (ccfreeze-1217: Control Centre compiled on the render thread)
	{ i=1; while [ $$i -le 300 ]; do echo "S t=$$i us=1 ok=1 name=mm_fs_solid->solid$$i k= | QuartzCore"; i=$$((i+1)); done; \
	  echo "R t=400 tid=1 main=1 us=900 ok=1 samples=1 topo=0 ds=0/0 label=sample.alias300 c0=80:15:1:1:5:0:1:5:0 a0=29:0:0:16:1:1 a1=29:8:0:16:1:1 | v mm_vs_pos_uv  | f solid300  | QuartzCore"; } > $(OUT)/pipelines-aliases.log
	$(OUT)/bin/mm-pipelines builtin $(OUT)/pipelines-aliases.log > $(OUT)/pipelines-aliases.out
	grep -q '1 R lines, 1 distinct pipelines: 1 built, 0 refused, 0 failed, 0 unreadable lines (300 specialized names from S lines)' $(OUT)/pipelines-aliases.out
	# several libraries (mk-mali-metal-cache.sh MM_CACHE_ROOT): a function is made from the first that has it. The test
	# frame's vertex and fragment functions are two bare AIR modules, so the pipeline naming both is built only when it
	# looks past the first library -- with QuartzCore's alone SpringBoard's RenderBox/Siri pipelines were refused on the
	# host and missing from every warm cache. Then MM_PIPELINES_KERNELS=1: every kernel of the libraries made as a compute
	# pipeline into the cache (the journal has no compute pipelines: cameracaptured's first boot compiled ~130-250).
	echo "R t=1 tid=1 main=1 us=9 ok=1 samples=1 topo=0 ds=0/0 label=sample.twolibs c0=80:15:0:1:0:0:1:0:0 a0=29:0:0:16:1:1 a1=29:8:0:16:1:1 | v mm_tri_vs  | f mm_tri_fs  | qc" > $(OUT)/pipelines-libs.log
	$(OUT)/bin/mm-pipelines builtin $(OUT)/pipelines-libs.log > $(OUT)/pipelines-libs1.out; test $$? -eq 1
	grep -q '1 R lines, 1 distinct pipelines: 0 built, 0 refused, 1 failed' $(OUT)/pipelines-libs1.out
	grep -q 'no function "mm_tri_vs" in the library' $(OUT)/pipelines-libs1.out
	rm -rf $(OUT)/pipelines-cache; mkdir -p $(OUT)/pipelines-cache
	MM_PIPELINES_CACHE=$(OUT)/pipelines-cache MM_PIPELINES_KERNELS=1 $(OUT)/bin/mm-pipelines builtin:$(GEN)/mm_tri_vs.bc:/nonexistent.metallib:$(GEN)/mm_tri_fs.bc:$(GEN)/mm_tg_cs.bc:$(GEN)/mm_scratch_cs.bc $(OUT)/pipelines-libs.log > $(OUT)/pipelines-libs.out
	grep -q '5 libraries (.* functions), 1 not readable' $(OUT)/pipelines-libs.out
	grep -q '1 R lines, 1 distinct pipelines: 1 built, 0 refused, 0 failed' $(OUT)/pipelines-libs.out
	grep -q '2 functions made from a library after the first' $(OUT)/pipelines-libs.out
	grep -q 'kernels: 2 in 5 libraries: 2 made, 0 refused, 0 failed' $(OUT)/pipelines-libs.out
	test "$$(ls $(OUT)/pipelines-cache/mali-metal/*.bin | wc -l)" -eq 4
	# the same from a list file, the kernels of one library only; the cache already has every entry: all found
	printf 'builtin\n$(GEN)/mm_tri_vs.bc\n$(GEN)/mm_tri_fs.bc\n$(GEN)/mm_tg_cs.bc\n$(GEN)/mm_scratch_cs.bc\n' > $(OUT)/pipelines-libs.list
	echo '$(GEN)/mm_tg_cs.bc' > $(OUT)/pipelines-kernels.list
	MM_PIPELINES_CACHE=$(OUT)/pipelines-cache MM_PIPELINES_KERNELS=$(OUT)/pipelines-kernels.list $(OUT)/bin/mm-pipelines @$(OUT)/pipelines-libs.list $(OUT)/pipelines-libs.log > $(OUT)/pipelines-libs2.out
	grep -q 'kernels: 1 in 1 libraries: 1 made' $(OUT)/pipelines-libs2.out
	grep -q 'shader cache .*: 0 compiled, 0 written, 3 found' $(OUT)/pipelines-libs2.out
	# the journal's K lines (compute pipelines, journalComputePipeline): each distinct one made once, from any library
	{ echo "K t=1 tid=1 main=0 us=5 ok=1 | k mm_tg_cs  | qc"; echo "K t=2 tid=2 main=0 us=5 ok=1 | k mm_tg_cs  | qc"; \
	  echo "K t=3 tid=1 main=0 us=5 ok=0 | k mm_nothing  | refused no | qc"; } > $(OUT)/pipelines-k.log
	MM_PIPELINES_CACHE=$(OUT)/pipelines-cache $(OUT)/bin/mm-pipelines builtin:$(GEN)/mm_tg_cs.bc $(OUT)/pipelines-k.log > $(OUT)/pipelines-k.out; test $$? -eq 1
	grep -q '3 K lines, 2 distinct compute pipelines: 1 built, 0 refused, 1 failed, 0 unreadable lines' $(OUT)/pipelines-k.out
	grep -q 'shader cache .*: 0 compiled, 0 written, 1 found' $(OUT)/pipelines-k.out
	MM_PIPELINES_DRAW=1 $(OUT)/bin/mm-pipelines builtin tests/pipelines-sample.log > $(OUT)/pipelines-draw.out; test $$? -eq 1
	grep -q 'draws: 1 of 1 built pipelines drawn, 0 refused, 0 failed; 2 job chains through pandecode, 0 not accepted' $(OUT)/pipelines-draw.out
	MM_PIPELINES_FRAME=1 $(OUT)/bin/mm-pipelines builtin tests/pipelines-sample.log > $(OUT)/pipelines-frame.out; test $$? -eq 1
	grep -q 'frame: 6 passes (0 offscreen, 5 levels of a chain, 1 on the drawable), 6 draws with 1 of 1 pipelines, one command buffer: 6 submissions, scheduled once all were in the kernel.s queue, completed, 6 of 6 decoded clean' $(OUT)/pipelines-frame.out

# No Mesa needed: the object layer and the stubs against the generated declarations, and the declarations against
# the bridge's own (tests/abi.c: each mmd_* has its nmb_*'s type).
abi: $(GEN)/.stamp
	$(CC) -std=c11 -Wall -Werror -Iinclude $(INCS) -fsyntax-only src/objects.c
	$(CC) -std=c11 -Wall -Werror -Iinclude $(INCS) -fsyntax-only $(GEN)/stubs.c
	$(CC) -std=c11 -Wall -Werror -Iinclude $(INCS) -fsyntax-only $(GEN)/abi_check.c
	@echo "mali-metal: every mmd_* has its nmb_*'s type"

clean:
	rm -rf $(OUT)
