; mm_sample1d_cs: a kernel sampling a 1D texture (MTLTextureType1D, a row) -- the shape of QuartzCore's lookup tables,
; which N5's backboardd made as 1D textures of R16Uint, R16Float, R32Float and RG32Float, 1024 to 4096 wide -- as the
; LLVM IR a Metal compiler would emit for
;
;     kernel void mm_sample1d_cs(texture1d<float> in [[texture(0)]], sampler s [[sampler(0)]],
;                                device float4 *out [[buffer(0)]], uint gid [[thread_position_in_grid]],
;                                uint n [[threads_per_grid]])
;     {
;       out[gid] = in.sample(s, (gid + 0.5) / n);
;     }
;
; One coordinate: the texture's descriptor has to say 1D for the sample to read the row (Bifrost's texture instruction
; takes the dimensionality from the descriptor). The argument order is the 1D form of air_intrinsics.c's table:
; coordinate, offset pair, level flag, level, minimum level, flags.
;
; Hand-written, ours, MIT: only the SHAPE of the metadata and of the intrinsic signature is Apple's convention.
source_filename = "mm_sample1d_cs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare { <4 x float>, i8 } @air.sample_texture_1d.v4f32(ptr addrspace(1), ptr addrspace(2), float, i1, i32, i1, float, float, i32)

define void @mm_sample1d_cs(ptr addrspace(1) %in, ptr addrspace(2) %s, ptr addrspace(1) %out, i32 %gid, i32 %n) local_unnamed_addr {
  %gf = uitofp i32 %gid to float
  %gc = fadd float %gf, 5.000000e-01
  %nf = uitofp i32 %n to float
  %c = fdiv float %gc, %nf
  %r = tail call { <4 x float>, i8 } @air.sample_texture_1d.v4f32(ptr addrspace(1) %in, ptr addrspace(2) %s, float %c, i1 true, i32 0, i1 true, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v = extractvalue { <4 x float>, i8 } %r, 0
  %t = zext i32 %gid to i64
  %po = getelementptr inbounds <4 x float>, ptr addrspace(1) %out, i64 %t
  store <4 x float> %v, ptr addrspace(1) %po, align 16
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @mm_sample1d_cs, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7, !8, !9}
!5 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture1d<float, sample>", !"air.arg_name", !"in"}
!6 = !{i32 1, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"s"}
!7 = !{i32 2, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"out"}
!8 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"gid"}
!9 = !{i32 4, !"air.threads_per_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"n"}
