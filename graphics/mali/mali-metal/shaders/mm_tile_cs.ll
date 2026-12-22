; mm_tile_cs: a tile shader -- a kernel whose first argument is the render pass's imageblock, what cameracaptured's
; VCPRender and Core Animation's tile_downsample_* are (the metadata's shape; the body only writes the imageblock's
; first pixel to a texture):
;
;     struct Px { half4 c [[color(0)]]; };
;     kernel void mm_tile_cs(imageblock<Px, imageblock_layout_explicit> block, texture2d<half, access::write> out
;                            [[texture(0)]], ushort2 lid [[thread_position_in_threadgroup]])
;
; Hand-written, ours, MIT.

source_filename = "mm_tile_cs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

%"struct.metal::_imageblock_base" = type { ptr addrspace(4) }

declare ptr addrspace(4) @air.imageblock_data(<2 x i16>, i32, i16) local_unnamed_addr
declare void @air.write_imageblock_slice_to_texture_2d.i16.v4f16(ptr addrspace(1), ptr addrspace(4), i1, <2 x i16>, <2 x i16>, <2 x i16>, i16, i1, i32) local_unnamed_addr

define void @mm_tile_cs(%"struct.metal::_imageblock_base" %block, ptr addrspace(1) %out, <2 x i16> %lid) local_unnamed_addr {
  %d = tail call ptr addrspace(4) @air.imageblock_data(<2 x i16> zeroinitializer, i32 0, i16 0)
  tail call void @air.write_imageblock_slice_to_texture_2d.i16.v4f16(ptr addrspace(1) %out, ptr addrspace(4) %d, i1 true, <2 x i16> zeroinitializer, <2 x i16> <i16 1, i16 1>, <2 x i16> %lid, i16 0, i1 false, i32 2)
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @mm_tile_cs, !3, !4}
!3 = !{}
!4 = !{!5, !8, !9}
!5 = !{i32 0, !"air.imageblock", !"explicit", !"air.imageblock_data_size", i32 8, !"air.struct_type_info", !6, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"imageblock<Px, layout_explicit>", !"air.arg_name", !"block"}
!6 = !{i32 0, i32 8, i32 0, !"half4", !"c", !7}
!7 = !{!"air.render_target", i32 0, i32 0}
!8 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<half, write>", !"air.arg_name", !"out"}
!9 = !{i32 2, !"air.thread_position_in_threadgroup", !"air.arg_type_name", !"ushort2", !"air.arg_name", !"lid"}
