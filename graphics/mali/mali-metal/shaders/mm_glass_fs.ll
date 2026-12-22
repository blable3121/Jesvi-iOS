; mm_glass_fs: a pane of glass, for mmtest's speed pictures: a rounded rectangle whose rim bends what is behind it (t, a
; blurred copy; m, a sharp one), each colour a little more than the last, livened and lit; as the AIR a Metal compiler emits for
;
;     fragment half4 mm_glass_fs(float2 uv [[stage_in]], texture2d<half> t [[texture(0)]], sampler s [[sampler(0)]],
;                                constant float4 *k [[buffer(0)]], texture2d<half> m [[texture(1)]])
;     { float2 p = (uv - 0.5) * k[0].xy, q = abs(p) - k[0].xy / 2 + k[0].z, o = max(q, 0);  // size, corner radius, rim width
;       float l = sqrt(dot(o, o) + 1e-4), d = l + min(max(q.x, q.y), 0) - k[0].z, e = saturate(d / k[0].w + 1);
;       float2 n = o / l * sign(p), off = n * (1 - sqrt(1 - e * e)) * k[1].x * k[1].yz, at = uv * k[2].xy + k[2].zw;
;       half3 c = {t.sample(s, at - off).r, t.sample(s, at - off * 1.0625).g, t.sample(s, at - off * 1.125).b};
;       c = mix(c, m.sample(s, at - off).rgb, e * k[1].w);
;       half y = dot(c, {0.2126, 0.7152, 0.0722}), a = saturate(0.5 - d);
;       c = y + (c - y) * 1.5 + max(dot(n, k[3].xy * {1, -1}) * e * e * e * e, 0) + k[3].z;
;       return half4(c * a, a); }
;
; Ours, MIT.
source_filename = "mm_glass_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare { <4 x half>, i8 } @air.sample_texture_2d.v4f16(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)
declare float @air.fast_fabs.f32(float)
declare float @air.fast_fmax.f32(float, float)
declare float @air.fast_fmin.f32(float, float)
declare float @air.fast_sqrt.f32(float)
declare float @air.sign.f32(float)

define <4 x half> @mm_glass_fs(<2 x float> %uv, ptr addrspace(1) %t, ptr addrspace(2) %s, ptr addrspace(2) noalias nocapture readonly align 16 dereferenceable(64) %k, ptr addrspace(1) %m) local_unnamed_addr {
  %x1 = extractelement <2 x float> %uv, i32 0
  %x2 = extractelement <2 x float> %uv, i32 1
  %x3 = load <4 x float>, ptr addrspace(2) %k, align 16
  %x4 = extractelement <4 x float> %x3, i32 0
  %x5 = load <4 x float>, ptr addrspace(2) %k, align 16
  %x6 = extractelement <4 x float> %x5, i32 1
  %x7 = load <4 x float>, ptr addrspace(2) %k, align 16
  %x8 = extractelement <4 x float> %x7, i32 2
  %x9 = load <4 x float>, ptr addrspace(2) %k, align 16
  %x10 = extractelement <4 x float> %x9, i32 3
  %x11 = fsub fast float %x1, 0.5
  %x12 = fmul fast float %x11, %x4
  %x13 = fsub fast float %x2, 0.5
  %x14 = fmul fast float %x13, %x6
  %x15 = tail call fast float @air.fast_fabs.f32(float %x12)
  %x16 = fmul fast float %x4, 0.5
  %x17 = fsub fast float %x15, %x16
  %x18 = fadd fast float %x17, %x8
  %x19 = tail call fast float @air.fast_fabs.f32(float %x14)
  %x20 = fmul fast float %x6, 0.5
  %x21 = fsub fast float %x19, %x20
  %x22 = fadd fast float %x21, %x8
  %x23 = tail call fast float @air.fast_fmax.f32(float %x18, float 0.0)
  %x24 = tail call fast float @air.fast_fmax.f32(float %x22, float 0.0)
  %x25 = fmul fast float %x23, %x23
  %x26 = fmul fast float %x24, %x24
  %x27 = fadd fast float %x25, %x26
  %x28 = fadd fast float %x27, 0x3F1A36E2E0000000
  %x29 = tail call fast float @air.fast_sqrt.f32(float %x28)
  %x30 = tail call fast float @air.fast_fmax.f32(float %x18, float %x22)
  %x31 = tail call fast float @air.fast_fmin.f32(float %x30, float 0.0)
  %x32 = fadd fast float %x29, %x31
  %x33 = fsub fast float %x32, %x8
  %x34 = fdiv fast float %x33, %x10
  %x35 = fadd fast float %x34, 1.0
  %x36 = tail call fast float @air.fast_fmax.f32(float %x35, float 0.0)
  %x37 = tail call fast float @air.fast_fmin.f32(float %x36, float 1.0)
  %x38 = fmul fast float %x37, %x37
  %x39 = fsub fast float 1.0, %x38
  %x40 = tail call fast float @air.fast_sqrt.f32(float %x39)
  %x41 = fsub fast float 1.0, %x40
  %x42 = fdiv fast float 1.0, %x29
  %x43 = fmul fast float %x23, %x42
  %x44 = tail call fast float @air.sign.f32(float %x12)
  %x45 = fmul fast float %x43, %x44
  %x46 = fmul fast float %x24, %x42
  %x47 = tail call fast float @air.sign.f32(float %x14)
  %x48 = fmul fast float %x46, %x47
  %x49 = getelementptr inbounds <4 x float>, ptr addrspace(2) %k, i64 1
  %x50 = load <4 x float>, ptr addrspace(2) %x49, align 16
  %x51 = extractelement <4 x float> %x50, i32 0
  %x52 = fmul fast float %x41, %x51
  %x53 = fmul fast float %x45, %x52
  %x54 = getelementptr inbounds <4 x float>, ptr addrspace(2) %k, i64 1
  %x55 = load <4 x float>, ptr addrspace(2) %x54, align 16
  %x56 = extractelement <4 x float> %x55, i32 1
  %x57 = fmul fast float %x53, %x56
  %x58 = fmul fast float %x48, %x52
  %x59 = getelementptr inbounds <4 x float>, ptr addrspace(2) %k, i64 1
  %x60 = load <4 x float>, ptr addrspace(2) %x59, align 16
  %x61 = extractelement <4 x float> %x60, i32 2
  %x62 = fmul fast float %x58, %x61
  %x63 = insertelement <2 x float> undef, float %x57, i32 0
  %x64 = insertelement <2 x float> %x63, float %x62, i32 1
  %x65 = getelementptr inbounds <4 x float>, ptr addrspace(2) %k, i64 2
  %x66 = load <4 x float>, ptr addrspace(2) %x65, align 16
  %x67 = extractelement <4 x float> %x66, i32 0
  %x68 = fmul fast float %x1, %x67
  %x69 = getelementptr inbounds <4 x float>, ptr addrspace(2) %k, i64 2
  %x70 = load <4 x float>, ptr addrspace(2) %x69, align 16
  %x71 = extractelement <4 x float> %x70, i32 2
  %x72 = fadd fast float %x68, %x71
  %x73 = getelementptr inbounds <4 x float>, ptr addrspace(2) %k, i64 2
  %x74 = load <4 x float>, ptr addrspace(2) %x73, align 16
  %x75 = extractelement <4 x float> %x74, i32 1
  %x76 = fmul fast float %x2, %x75
  %x77 = getelementptr inbounds <4 x float>, ptr addrspace(2) %k, i64 2
  %x78 = load <4 x float>, ptr addrspace(2) %x77, align 16
  %x79 = extractelement <4 x float> %x78, i32 3
  %x80 = fadd fast float %x76, %x79
  %x81 = insertelement <2 x float> undef, float %x72, i32 0
  %x82 = insertelement <2 x float> %x81, float %x80, i32 1
  %x83 = fmul fast <2 x float> %x64, <float 1.0, float 1.0>
  %x84 = fsub fast <2 x float> %x82, %x83
  %x85 = tail call { <4 x half>, i8 } @air.sample_texture_2d.v4f16(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x float> %x84, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)
  %x86 = extractvalue { <4 x half>, i8 } %x85, 0
  %x87 = extractelement <4 x half> %x86, i32 0
  %x88 = fmul fast <2 x float> %x64, <float 1.0625, float 1.0625>
  %x89 = fsub fast <2 x float> %x82, %x88
  %x90 = tail call { <4 x half>, i8 } @air.sample_texture_2d.v4f16(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x float> %x89, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)
  %x91 = extractvalue { <4 x half>, i8 } %x90, 0
  %x92 = extractelement <4 x half> %x91, i32 1
  %x93 = fmul fast <2 x float> %x64, <float 1.125, float 1.125>
  %x94 = fsub fast <2 x float> %x82, %x93
  %x95 = tail call { <4 x half>, i8 } @air.sample_texture_2d.v4f16(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x float> %x94, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)
  %x96 = extractvalue { <4 x half>, i8 } %x95, 0
  %x97 = extractelement <4 x half> %x96, i32 2
  %x98 = fmul fast <2 x float> %x64, <float 1.0, float 1.0>
  %x99 = fsub fast <2 x float> %x82, %x98
  %x100 = tail call { <4 x half>, i8 } @air.sample_texture_2d.v4f16(ptr addrspace(1) %m, ptr addrspace(2) %s, <2 x float> %x99, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)
  %x101 = extractvalue { <4 x half>, i8 } %x100, 0
  %x102 = getelementptr inbounds <4 x float>, ptr addrspace(2) %k, i64 1
  %x103 = load <4 x float>, ptr addrspace(2) %x102, align 16
  %x104 = extractelement <4 x float> %x103, i32 3
  %x105 = fmul fast float %x37, %x104
  %x106 = fptrunc float %x105 to half
  %x107 = extractelement <4 x half> %x101, i32 0
  %x108 = fsub fast half %x107, %x87
  %x109 = fmul fast half %x108, %x106
  %x110 = fadd fast half %x87, %x109
  %x111 = extractelement <4 x half> %x101, i32 1
  %x112 = fsub fast half %x111, %x92
  %x113 = fmul fast half %x112, %x106
  %x114 = fadd fast half %x92, %x113
  %x115 = extractelement <4 x half> %x101, i32 2
  %x116 = fsub fast half %x115, %x97
  %x117 = fmul fast half %x116, %x106
  %x118 = fadd fast half %x97, %x117
  %x119 = fmul fast half %x110, 0xH32CE
  %x120 = fmul fast half %x114, 0xH39B9
  %x121 = fadd fast half %x119, %x120
  %x122 = fmul fast half %x118, 0xH2C9E
  %x123 = fadd fast half %x121, %x122
  %x124 = getelementptr inbounds <4 x float>, ptr addrspace(2) %k, i64 3
  %x125 = load <4 x float>, ptr addrspace(2) %x124, align 16
  %x126 = extractelement <4 x float> %x125, i32 0
  %x127 = fmul fast float %x45, %x126
  %x128 = getelementptr inbounds <4 x float>, ptr addrspace(2) %k, i64 3
  %x129 = load <4 x float>, ptr addrspace(2) %x128, align 16
  %x130 = extractelement <4 x float> %x129, i32 1
  %x131 = fmul fast float %x48, %x130
  %x132 = fsub fast float %x127, %x131
  %x133 = fmul fast float %x37, %x37
  %x134 = fmul fast float %x37, %x37
  %x135 = fmul fast float %x133, %x134
  %x136 = fmul fast float %x132, %x135
  %x137 = tail call fast float @air.fast_fmax.f32(float %x136, float 0.0)
  %x138 = fptrunc float %x137 to half
  %x139 = getelementptr inbounds <4 x float>, ptr addrspace(2) %k, i64 3
  %x140 = load <4 x float>, ptr addrspace(2) %x139, align 16
  %x141 = extractelement <4 x float> %x140, i32 2
  %x142 = fptrunc float %x141 to half
  %x143 = fadd fast half %x138, %x142
  %x144 = fsub fast float 0.5, %x33
  %x145 = tail call fast float @air.fast_fmax.f32(float %x144, float 0.0)
  %x146 = tail call fast float @air.fast_fmin.f32(float %x145, float 1.0)
  %x147 = fptrunc float %x146 to half
  %x148 = fsub fast half %x110, %x123
  %x149 = fmul fast half %x148, 0xH3E00
  %x150 = fadd fast half %x123, %x149
  %x151 = fadd fast half %x150, %x143
  %x152 = fmul fast half %x151, %x147
  %x153 = insertelement <4 x half> undef, half %x152, i32 0
  %x154 = fsub fast half %x114, %x123
  %x155 = fmul fast half %x154, 0xH3E00
  %x156 = fadd fast half %x123, %x155
  %x157 = fadd fast half %x156, %x143
  %x158 = fmul fast half %x157, %x147
  %x159 = insertelement <4 x half> %x153, half %x158, i32 1
  %x160 = fsub fast half %x118, %x123
  %x161 = fmul fast half %x160, 0xH3E00
  %x162 = fadd fast half %x123, %x161
  %x163 = fadd fast half %x162, %x143
  %x164 = fmul fast half %x163, %x147
  %x165 = insertelement <4 x half> %x159, half %x164, i32 2
  %x166 = insertelement <4 x half> %x165, half %x147, i32 3
  ret <4 x half> %x166
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @mm_glass_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"half4"}
!5 = !{!6, !7, !8, !9, !10}
!6 = !{i32 0, !"air.fragment_input", !"generated(2uvDv2_f)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!7 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<half, sample>", !"air.arg_name", !"t"}
!8 = !{i32 2, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"s"}
!9 = !{i32 3, !"air.buffer", !"air.buffer_size", i32 64, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"k"}
!10 = !{i32 4, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<half, sample>", !"air.arg_name", !"m"}
