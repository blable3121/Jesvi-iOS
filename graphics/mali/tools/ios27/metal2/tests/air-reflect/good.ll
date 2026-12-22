; tools/ios27/metal2/tests/air-reflect/good.ll: test input for AirReflect.h, written by hand. It has the metadata shape the Metal
; compiler writes for [[visible]] / [[stitchable]] functions (see the head of AirReflect.h); the bodies do nothing. It also has
; what makes the value numbering interesting: global variables before the functions, an alias after them, and module constants
; that are not integers. mkfixtures.sh turns it into fixtures.h.
target triple = "air64-apple-ios16.0.0"

@gf = global float 1.5
@gi = global i64 77
@gv = global <2 x i32> <i32 9, i32 0>

define <4 x float> @k1(<4 x float> %s, float %a) { ret <4 x float> %s }
define <4 x float> @k2(ptr addrspace(1) %t, ptr addrspace(2) %smp, [4 x <4 x float>] %m, <4 x float> %e, <2 x float> %p, <3 x float> %q, <2 x float> %c) { ret <4 x float> %e }
define <2 x float> @w1(<2 x float> %p, i32 %n, <4 x half> %h) { ret <2 x float> %p }
define void @t2(<4 x float> %a) { ret void }
define <4 x float> @v1(<4 x float> %a, i32 %b) { ret <4 x float> %a }
define <4 x half> @big(ptr %o, i1 %b, ptr addrspace(2) %p, ptr addrspace(1) %t, ptr addrspace(2) %s) { ret <4 x half> zeroinitializer }
define <4 x float> @g(<4 x float> %in0, float %in1) { ret <4 x float> %in0 }
declare <4 x float> @load_f4(ptr)

@k1_too = alias <4 x float> (<4 x float>, float), ptr @k1

!air.visible = !{!10, !20, !40, !50, !55, !60, !90}
!air.version = !{!1}
!1 = !{i32 2, i32 7, i32 0}

; scalar and vector types
!100 = !{!"air.float_type", i32 4, i32 4, null}
!101 = !{!"air.half_type", i32 2, i32 2, null}
!102 = !{!"air.int_type", i32 4, i32 4, null}
!103 = !{!"air.uint_type", i32 4, i32 4, null}
!104 = !{!"air.short_type", i32 2, i32 2, null}
!105 = !{!"air.ushort_type", i32 2, i32 2, null}
!106 = !{!"air.char_type", i32 1, i32 1, null}
!107 = !{!"air.uchar_type", i32 1, i32 1, null}
!108 = !{!"air.bool_type", i32 1, i32 1, null}
!109 = !{!"air.long_type", i32 8, i32 8, null}
!110 = !{!"air.ulong_type", i32 8, i32 8, null}
!111 = !{!"air.vector_type", i32 16, i32 16, null, !100, i32 4}
!112 = !{!"air.vector_type", i32 8, i32 8, null, !100, i32 2}
!113 = !{!"air.vector_type", i32 16, i32 16, null, !100, i32 3}
!114 = !{!"air.vector_type", i32 8, i32 8, null, !101, i32 4}
!115 = !{!"air.matrix_type", i32 64, i32 16, null, !100, i32 4, i32 4}
!116 = !{!"air.matrix_type", i32 48, i32 16, null, !100, i32 3, i32 3}
!117 = !{!"air.matrix_type", i32 24, i32 8, null, !101, i32 3, i32 3}
!118 = !{!"air.matrix_type", i32 32, i32 16, null, !100, i32 2, i32 4}
!119 = !{!"air.vector_type", i32 16, i32 16, null, !102, i32 4}
!120 = !{!"air.vector_type", i32 16, i32 16, null, !103, i32 3}
!121 = !{!"air.vector_type", i32 2, i32 2, null, !108, i32 2}
!122 = !{!"air.texture_2d_type", i32 8, i32 8, null, !100, !"sample"}
!123 = !{!"air.sampler_type", i32 8, i32 8, null}
!124 = !{!"air.texture_2d_type", i32 8, i32 8, null, !101, !"read"}
!125 = !{!"air.texture_3d_type", i32 8, i32 8, null, !100, !"write"}
!126 = !{!"air.depth_2d_type", i32 8, i32 8, null, !100, !"sample"}
!127 = !{!"air.pointer_type", i32 8, i32 8, null, !128}
!128 = !{!"air.float_type", i32 4, i32 4, !129}
!129 = !{!"air.address_space", i32 2}
!130 = !{!"air.lvalue_reference_type", i32 8, i32 8, null, !116}

; stitching types: the description, then the four helpers (one real function here, the rest left null)
!200 = !{!"air.stitching_type", !111, ptr @load_f4, null, null, null}
!201 = !{!"air.stitching_type", !100, null, null, null, null}
!202 = !{!"air.stitching_type", !112, null, null, null, null}
!203 = !{!"air.stitching_type", !113, null, null, null, null}
!204 = !{!"air.stitching_type", !114, null, null, null, null}
!205 = !{!"air.stitching_type", !102, null, null, null, null}
!206 = !{!"air.stitching_type", !300, null, null, null, null}
!207 = !{!"air.stitching_type", !310, null, null, null, null}
!208 = !{!"air.stitching_type", !320, null, null, null, null}
!209 = !{!"air.stitching_type", !108, null, null, null, null}
!210 = !{!"air.stitching_type", !127, null, null, null, null}
!211 = !{!"air.stitching_type", !122, null, null, null, null}
!212 = !{!"air.stitching_type", !123, null, null, null, null}

; struct coreimage::sampler { texture2d<float> t; sampler s; float4x4 m; float4 e; }   struct coreimage::destination { float2 c; }
!300 = !{!"air.struct_type", i32 96, i32 16, null, !"coreimage::sampler", !301}
!301 = !{!302, !303, !304, !305}
!302 = !{!"air.record_field", i32 0, i32 8, !122, !"t", null}
!303 = !{!"air.record_field", i32 8, i32 8, !123, !"s", null}
!304 = !{!"air.record_field", i32 16, i32 16, !115, !"m", null}
!305 = !{!"air.record_field", i32 80, i32 16, !111, !"e", null}
!310 = !{!"air.struct_type", i32 8, i32 8, null, !"coreimage::destination", !311}
!311 = !{!312}
!312 = !{!"air.record_field", i32 0, i32 8, !112, !"c", null}

; struct inner { float3x3 m; half4 h; bool b; }   struct outer { inner i[2]; every other kind of member, the last a reference (constant float3x3&) }
!320 = !{!"air.struct_type", i32 304, i32 16, null, !"outer", !321}
!321 = !{!322, !325, !326, !327, !328, !329, !330, !331, !332, !333, !334, !335, !336, !337, !338, !339, !344}
!322 = !{!"air.record_field", i32 0, i32 16, !323, !"i", null}
!323 = !{!"air.array_type", i32 128, i32 16, null, !324, i32 2}
!324 = !{!"air.struct_type", i32 64, i32 16, null, !"inner", !340}
!325 = !{!"air.record_field", i32 128, i32 16, !103, !"u", null}
!326 = !{!"air.record_field", i32 132, i32 4, !104, !"s", null}
!327 = !{!"air.record_field", i32 134, i32 2, !105, !"us", null}
!328 = !{!"air.record_field", i32 136, i32 8, !106, !"c", null}
!329 = !{!"air.record_field", i32 137, i32 1, !107, !"uc", null}
!330 = !{!"air.record_field", i32 144, i32 16, !109, !"l", null}
!331 = !{!"air.record_field", i32 152, i32 8, !110, !"ul", null}
!332 = !{!"air.record_field", i32 160, i32 16, !119, !"iv", null}
!333 = !{!"air.record_field", i32 176, i32 16, !120, !"uv", null}
!334 = !{!"air.record_field", i32 192, i32 16, !121, !"bv", null}
!335 = !{!"air.record_field", i32 200, i32 8, !117, !"hm", null}
!336 = !{!"air.record_field", i32 224, i32 16, !118, !"f24", null}
!337 = !{!"air.record_field", i32 256, i32 16, !124, !"tr", null}
!338 = !{!"air.record_field", i32 264, i32 8, !125, !"t3", null}
!339 = !{!"air.record_field", i32 272, i32 16, !126, !"td", null}
!344 = !{!"air.record_field", i32 280, i32 8, !130, !"rm", null}
!340 = !{!341, !342, !343}
!341 = !{!"air.record_field", i32 0, i32 16, !116, !"m", null}
!342 = !{!"air.record_field", i32 48, i32 16, !114, !"h", null}
!343 = !{!"air.record_field", i32 56, i32 8, !108, !"b", null}

; [[stitchable]] float4 k1(float4 s, float a)
!10 = !{ptr @k1, !11, !13, !16}
!11 = !{!12}
!12 = !{!"air.visible_output", !"air.arg_type_name", !"float4"}
!13 = !{!14, !15}
!14 = !{i32 0, !"air.visible_input", !"air.arg_type_name", !"float4", !"air.arg_name", !"s"}
!15 = !{i32 1, !"air.visible_input", !"air.arg_type_name", !"float", !"air.arg_name", !"a"}
!16 = !{!"air.stitching_info", !200, !17, !18}
!17 = !{!"air.stitching_argument", !200, !"s"}
!18 = !{!"air.stitching_argument", !201, !"a"}

; [[stitchable]] float4 k2(coreimage::sampler src, float2 p, float3 q, coreimage::destination d): 4 arguments in the source,
; 7 after the compiler split the structs (the inputs list, not filled in here: the reader must not use it)
!20 = !{ptr @k2, !11, !21, !22}
!21 = !{}
!22 = !{!"air.stitching_info", !200, !23, !24, !25, !26}
!23 = !{!"air.stitching_argument", !206, !"src"}
!24 = !{!"air.stitching_argument", !202, !"p"}
!25 = !{!"air.stitching_argument", !203, !"q"}
!26 = !{!"air.stitching_argument", !207, !"d"}

; [[stitchable]] float2 w1(float2 p, int n, half4 h)
!40 = !{ptr @w1, !21, !21, !41}
!41 = !{!"air.stitching_info", !202, !42, !43, !44}
!42 = !{!"air.stitching_argument", !202, !"p"}
!43 = !{!"air.stitching_argument", !205, !"n"}
!44 = !{!"air.stitching_argument", !204, !"h"}

; [[stitchable]] void t2(float4 a)
!50 = !{ptr @t2, !21, !21, !51}
!51 = !{!"air.stitching_info", null, !52}
!52 = !{!"air.stitching_argument", !200, !"a"}

; [[visible]] float4 v1(float4 a, int b): visible, not stitchable: three operands
!55 = !{ptr @v1, !11, !21}

; [[stitchable]] half4 big(outer o, bool b, constant float *p, texture2d<float> t, sampler s)
!60 = !{ptr @big, !21, !21, !61}
!61 = !{!"air.stitching_info", !204, !62, !63, !64, !65, !66}
!62 = !{!"air.stitching_argument", !208, !"o"}
!63 = !{!"air.stitching_argument", !209, !"b"}
!64 = !{!"air.stitching_argument", !210, !"p"}
!65 = !{!"air.stitching_argument", !211, !"t"}
!66 = !{!"air.stitching_argument", !212, !"s"}

; a function that was itself made by stitching: its arguments have no names
!90 = !{ptr @g, !21, !21, !91}
!91 = !{!"air.stitching_info", !200, !92, !93}
!92 = !{!"air.stitching_argument", !200}
!93 = !{!"air.stitching_argument", !201}
