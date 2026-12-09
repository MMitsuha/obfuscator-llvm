; Vector-instruction support probe: one function per shape.
; Run: opt -S -load-pass-plugin=build/libLLVMObfuscator.dylib -passes=vm -obf-verbose probe_vec.ll
; Record per-function [vm] virtualised / skip / fail reasons.

; (constant vectors are inlined below -- a global reference yields a ptr in
;  opaque-pointer IR, not the aggregate value)

define void @f_loadstore(ptr %p) {
entry:
  %v = load <4 x i32>, ptr %p
  store <4 x i32> %v, ptr %p
  ret void
}

define i32 @f_insert_extract(<4 x i32> %v) {
entry:
  %i = insertelement <4 x i32> %v, i32 7, i32 2
  %e = extractelement <4 x i32> %i, i32 2
  ret i32 %e
}

define i32 @f_insert_extract_var(<4 x i32> %v, i32 %idx) {
entry:
  %i = insertelement <4 x i32> %v, i32 7, i32 %idx
  %e = extractelement <4 x i32> %i, i32 %idx
  %s = add i32 %e, 1
  ret i32 %s
}

define <4 x i32> @f_shuffle(<4 x i32> %a, <4 x i32> %b) {
entry:
  %s = shufflevector <4 x i32> %a, <4 x i32> %b, <4 x i32> <i32 0, i32 5, i32 2, i32 6>
  ret <4 x i32> %s
}

define <4 x i32> @f_shuffle_undef(<4 x i32> %a) {
entry:
  %s = shufflevector <4 x i32> %a, <4 x i32> poison, <4 x i32> <i32 0, i32 poison, i32 2, i32 poison>
  ret <4 x i32> %s
}

define <2 x i64> @f_bitcast(<4 x i32> %v) {
entry:
  %b = bitcast <4 x i32> %v to <2 x i64>
  ret <2 x i64> %b
}

define <4 x i32> @f_arith(<4 x i32> %a, <4 x i32> %b) {
entry:
  %s = add <4 x i32> %a, %b
  %m = mul <4 x i32> %s, %a
  %sh = shl <4 x i32> %m, <i32 1, i32 1, i32 1, i32 1>
  %x = xor <4 x i32> %sh, %b
  ret <4 x i32> %x
}

define <4 x float> @f_farith(<4 x float> %a, <4 x float> %b) {
entry:
  %s = fadd <4 x float> %a, %b
  %m = fmul <4 x float> %s, %b
  ret <4 x float> %m
}

define <4 x i32> @f_select(i1 %c, <4 x i32> %a, <4 x i32> %b) {
entry:
  %s = select i1 %c, <4 x i32> %a, <4 x i32> %b
  ret <4 x i32> %s
}

define <4 x i32> @f_phi_loop(ptr %p, i32 %n) {
entry:
  br label %loop
loop:
  %i = phi i32 [0, %entry], [%in, %loop]
  %v = phi <4 x i32> [<i32 0, i32 0, i32 0, i32 0>, %entry], [%vn, %loop]
  %ld = load <4 x i32>, ptr %p
  %vn = add <4 x i32> %v, %ld
  %in = add i32 %i, 1
  %c = icmp slt i32 %in, %n
  br i1 %c, label %loop, label %exit
exit:
  ret <4 x i32> %v
}

define <4 x i32> @f_const_ops() {
entry:
  %s = add <4 x i32> <i32 1, i32 2, i32 3, i32 4>, <i32 10, i32 20, i32 30, i32 40>
  %e = extractelement <4 x i32> %s, i32 0
  %z = insertelement <4 x i32> poison, i32 %e, i32 3
  ret <4 x i32> %z
}

define i32 @f_mask_vec(<8 x i1> %m) {
entry:
  %e0 = extractelement <8 x i1> %m, i32 0
  %x = zext i1 %e0 to i32
  %e1 = extractelement <8 x i1> <i1 true, i1 false, i1 true, i1 true, i1 false, i1 false, i1 true, i1 false>, i32 7
  %y = zext i1 %e1 to i32
  %s = add i32 %x, %y
  ret i32 %s
}

declare i32 @helper.scalar(i32)

define i32 @f_call_aggret(ptr %p) {
entry:
  %v = load <4 x i32>, ptr %p
  %r = call <4 x i32> @agg_ret_helper(<4 x i32> %v)
  %e = extractelement <4 x i32> %r, i32 1
  %s = trunc i32 %e to i8
  %w = zext i8 %s to i32
  ret i32 %w
}

define internal <4 x i32> @agg_ret_helper(<4 x i32> %v) {
entry:
  %i = insertelement <4 x i32> %v, i32 99, i32 1
  ret <4 x i32> %i
}

define <4 x i32> @f_varagg_gep(ptr %p, i32 %off) {
entry:
  %g = getelementptr <4 x i32>, ptr %p, i32 %off
  %v = load <4 x i32>, ptr %g
  ret <4 x i32> %v
}
define <4 x i1> @f_vicmp(<4 x i32> %a, <4 x i32> %b) {
entry:
  %c = icmp slt <4 x i32> %a, %b
  ret <4 x i1> %c
}

define <4 x i32> @f_vsel_vcond(<4 x i32> %a, <4 x i32> %b, <4 x i32> %x) {
entry:
  %cond = icmp slt <4 x i32> %x, %a
  %s = select <4 x i1> %cond, <4 x i32> %a, <4 x i32> %b
  ret <4 x i32> %s
}

define <2 x double> @f_fcast_mix(<4 x i32> %a) {
entry:
  %w = trunc <4 x i32> %a to <4 x i16>
  %e = zext <4 x i16> %w to <4 x i32>
  %f = sitofp <4 x i32> %e to <4 x float>
  %g = fpext <4 x float> %f to <4 x double>
  %s = shufflevector <4 x double> %g, <4 x double> poison, <2 x i32> <i32 0, i32 2>
  ret <2 x double> %s
}

; ---------------------------------------------------------------------------
; Vector <-> scalar bitcasts (gap follow-up to item 2). The vec->scalar
; direction is eagerly desugared into a leaf load (desugarScalarResultBitcasts);
; the scalar->vec direction is a repr root rebuilt by 5b's temp-alloca path;
; the roundtrip binds both in one function.
; ---------------------------------------------------------------------------
define i64 @f_bc_to_scalar(<2 x i32> %v) {
entry:
  %b = bitcast <2 x i32> %v to i64
  ret i64 %b
}

define <2 x i32> @f_bc_from_scalar(i64 %s) {
entry:
  %b = bitcast i64 %s to <2 x i32>
  ret <2 x i32> %b
}

define i64 @f_bc_roundtrip(i64 %s) {
entry:
  %v = bitcast i64 %s to <2 x i32>
  %b = bitcast <2 x i32> %v to i64
  ret i64 %b
}

; ---------------------------------------------------------------------------
; Differential driver: main() exercises every probe shape with fixed inputs,
; folds each result into one accumulator, and prints the accumulator after
; EVERY helper (step-labelled R= lines) so a base-vs-obf diff pinpoints the
; first diverging shape. The obf-all run virtualises main itself when its
; bodies bind; printf rides the item-4 variadic trampoline either way.
; ---------------------------------------------------------------------------
@pbuf = private constant [16 x i32] [i32 111, i32 222, i32 -33, i32 4444, i32 5, i32 66, i32 -777, i32 8888, i32 9, i32 10, i32 11, i32 12, i32 -13, i32 14, i32 15, i32 16]
@wbuf = private unnamed_addr global [16 x i32] zeroinitializer, align 16
@vfmt = private constant [8 x i8] c"S%c=%u\0A\00"
declare i32 @printf(ptr, ...)

define i32 @main() {
entry:
  %sc = alloca [16 x i32]

  %acc1 = mul i32 1, 33
  %v1 = load <4 x i32>, ptr @pbuf
  %g4 = getelementptr [16 x i32], ptr @pbuf, i64 0, i64 4
  %v2 = load <4 x i32>, ptr %g4
  %g8 = getelementptr [16 x i32], ptr @pbuf, i64 0, i64 8
  %v3 = load <4 x i32>, ptr %g8
  %f1 = bitcast <4 x i32> %v1 to <4 x float>
  %f2 = bitcast <4 x i32> %v2 to <4 x float>
  call void @f_loadstore(ptr @wbuf)
  %w0 = load <4 x i32>, ptr @wbuf
  store <4 x i32> %w0, ptr %sc
  %wg0 = getelementptr i32, ptr %sc, i64 0
  %wg1 = getelementptr i32, ptr %sc, i64 1
  %wl0 = load i32, ptr %wg0
  %wl1 = load i32, ptr %wg1
  %acc2 = mul i32 %acc1, 33
  %acc3 = add i32 %acc2, %wl0
  %acc4 = mul i32 %acc3, 33
  %acc5 = add i32 %acc4, %wl1
  %sp1 = call i32 (ptr, ...) @printf(ptr @vfmt, i8 48, i32 %acc5)
  %r1 = call i32 @f_insert_extract(<4 x i32> %v1)
  %acc6 = mul i32 %acc5, 33
  %acc7 = add i32 %acc6, %r1
  %sp2 = call i32 (ptr, ...) @printf(ptr @vfmt, i8 52, i32 %acc7)
  %r2 = call i32 @f_insert_extract_var(<4 x i32> %v1, i32 2)
  %acc8 = mul i32 %acc7, 33
  %acc9 = add i32 %acc8, %r2
  %sp3 = call i32 (ptr, ...) @printf(ptr @vfmt, i8 52, i32 %acc9)
  %r3 = call i32 @f_mask_vec(<8 x i1> <i1 true, i1 false, i1 true, i1 true, i1 false, i1 false, i1 true, i1 false>)
  %acc10 = mul i32 %acc9, 33
  %acc11 = add i32 %acc10, %r3
  %sp4 = call i32 (ptr, ...) @printf(ptr @vfmt, i8 53, i32 %acc11)
  %r4 = call i32 @f_call_aggret(ptr @pbuf)
  %acc12 = mul i32 %acc11, 33
  %acc13 = add i32 %acc12, %r4
  %sp5 = call i32 (ptr, ...) @printf(ptr @vfmt, i8 53, i32 %acc13)
  %rv1 = call <4 x i32> @f_shuffle(<4 x i32> %v1, <4 x i32> %v2)
  store <4 x i32> %rv1, ptr %sc
  %lg1_0 = getelementptr i32, ptr %sc, i64 0
  %ll1_0 = load i32, ptr %lg1_0
  %acc14 = mul i32 %acc13, 33
  %acc15 = add i32 %acc14, %ll1_0
  %lg1_1 = getelementptr i32, ptr %sc, i64 1
  %ll1_1 = load i32, ptr %lg1_1
  %acc16 = mul i32 %acc15, 33
  %acc17 = add i32 %acc16, %ll1_1
  %lg1_2 = getelementptr i32, ptr %sc, i64 2
  %ll1_2 = load i32, ptr %lg1_2
  %acc18 = mul i32 %acc17, 33
  %acc19 = add i32 %acc18, %ll1_2
  %lg1_3 = getelementptr i32, ptr %sc, i64 3
  %ll1_3 = load i32, ptr %lg1_3
  %acc20 = mul i32 %acc19, 33
  %acc21 = add i32 %acc20, %ll1_3
  %sp6 = call i32 (ptr, ...) @printf(ptr @vfmt, i8 97, i32 %acc21)
  %rv3 = call <4 x i32> @f_arith(<4 x i32> %v1, <4 x i32> %v2)
  store <4 x i32> %rv3, ptr %sc
  %lg3_0 = getelementptr i32, ptr %sc, i64 0
  %ll3_0 = load i32, ptr %lg3_0
  %acc30 = mul i32 %acc20, 33
  %acc31 = add i32 %acc30, %ll3_0
  %lg3_1 = getelementptr i32, ptr %sc, i64 1
  %ll3_1 = load i32, ptr %lg3_1
  %acc32 = mul i32 %acc31, 33
  %acc33 = add i32 %acc32, %ll3_1
  %lg3_2 = getelementptr i32, ptr %sc, i64 2
  %ll3_2 = load i32, ptr %lg3_2
  %acc34 = mul i32 %acc33, 33
  %acc35 = add i32 %acc34, %ll3_2
  %lg3_3 = getelementptr i32, ptr %sc, i64 3
  %ll3_3 = load i32, ptr %lg3_3
  %acc36 = mul i32 %acc35, 33
  %acc37 = add i32 %acc36, %ll3_3
  %sp8 = call i32 (ptr, ...) @printf(ptr @vfmt, i8 99, i32 %acc37)
  %rv4 = call <4 x i32> @f_select(i1 true, <4 x i32> %v1, <4 x i32> %v2)
  store <4 x i32> %rv4, ptr %sc
  %lg4_0 = getelementptr i32, ptr %sc, i64 0
  %ll4_0 = load i32, ptr %lg4_0
  %acc38 = mul i32 %acc37, 33
  %acc39 = add i32 %acc38, %ll4_0
  %lg4_1 = getelementptr i32, ptr %sc, i64 1
  %ll4_1 = load i32, ptr %lg4_1
  %acc40 = mul i32 %acc39, 33
  %acc41 = add i32 %acc40, %ll4_1
  %lg4_2 = getelementptr i32, ptr %sc, i64 2
  %ll4_2 = load i32, ptr %lg4_2
  %acc42 = mul i32 %acc41, 33
  %acc43 = add i32 %acc42, %ll4_2
  %lg4_3 = getelementptr i32, ptr %sc, i64 3
  %ll4_3 = load i32, ptr %lg4_3
  %acc44 = mul i32 %acc43, 33
  %acc45 = add i32 %acc44, %ll4_3
  %sp9 = call i32 (ptr, ...) @printf(ptr @vfmt, i8 100, i32 %acc45)
  %rv5 = call <4 x i32> @f_phi_loop(ptr @pbuf, i32 4)
  store <4 x i32> %rv5, ptr %sc
  %lg5_0 = getelementptr i32, ptr %sc, i64 0
  %ll5_0 = load i32, ptr %lg5_0
  %acc46 = mul i32 %acc45, 33
  %acc47 = add i32 %acc46, %ll5_0
  %lg5_1 = getelementptr i32, ptr %sc, i64 1
  %ll5_1 = load i32, ptr %lg5_1
  %acc48 = mul i32 %acc47, 33
  %acc49 = add i32 %acc48, %ll5_1
  %lg5_2 = getelementptr i32, ptr %sc, i64 2
  %ll5_2 = load i32, ptr %lg5_2
  %acc50 = mul i32 %acc49, 33
  %acc51 = add i32 %acc50, %ll5_2
  %lg5_3 = getelementptr i32, ptr %sc, i64 3
  %ll5_3 = load i32, ptr %lg5_3
  %acc52 = mul i32 %acc51, 33
  %acc53 = add i32 %acc52, %ll5_3
  %sp10 = call i32 (ptr, ...) @printf(ptr @vfmt, i8 101, i32 %acc53)
  %rv6 = call <4 x i32> @f_const_ops()
  store <4 x i32> %rv6, ptr %sc
  %lg6_0 = getelementptr i32, ptr %sc, i64 0
  %ll6_0 = load i32, ptr %lg6_0
  %acc54 = mul i32 %acc53, 33
  %acc55 = add i32 %acc54, %ll6_0
  %lg6_1 = getelementptr i32, ptr %sc, i64 1
  %ll6_1 = load i32, ptr %lg6_1
  %acc56 = mul i32 %acc55, 33
  %acc57 = add i32 %acc56, %ll6_1
  %lg6_2 = getelementptr i32, ptr %sc, i64 2
  %ll6_2 = load i32, ptr %lg6_2
  %acc58 = mul i32 %acc57, 33
  %acc59 = add i32 %acc58, %ll6_2
  %lg6_3 = getelementptr i32, ptr %sc, i64 3
  %ll6_3 = load i32, ptr %lg6_3
  %acc60 = mul i32 %acc59, 33
  %acc61 = add i32 %acc60, %ll6_3
  %sp11 = call i32 (ptr, ...) @printf(ptr @vfmt, i8 102, i32 %acc61)
  %rv7 = call <4 x i32> @f_varagg_gep(ptr @pbuf, i32 3)
  store <4 x i32> %rv7, ptr %sc
  %lg7_0 = getelementptr i32, ptr %sc, i64 0
  %ll7_0 = load i32, ptr %lg7_0
  %acc62 = mul i32 %acc61, 33
  %acc63 = add i32 %acc62, %ll7_0
  %lg7_1 = getelementptr i32, ptr %sc, i64 1
  %ll7_1 = load i32, ptr %lg7_1
  %acc64 = mul i32 %acc63, 33
  %acc65 = add i32 %acc64, %ll7_1
  %lg7_2 = getelementptr i32, ptr %sc, i64 2
  %ll7_2 = load i32, ptr %lg7_2
  %acc66 = mul i32 %acc65, 33
  %acc67 = add i32 %acc66, %ll7_2
  %lg7_3 = getelementptr i32, ptr %sc, i64 3
  %ll7_3 = load i32, ptr %lg7_3
  %acc68 = mul i32 %acc67, 33
  %acc69 = add i32 %acc68, %ll7_3
  %sp12 = call i32 (ptr, ...) @printf(ptr @vfmt, i8 103, i32 %acc69)
  %rv8 = call <4 x i32> @f_vsel_vcond(<4 x i32> %v1, <4 x i32> %v2, <4 x i32> %v3)
  store <4 x i32> %rv8, ptr %sc
  %lg8_0 = getelementptr i32, ptr %sc, i64 0
  %ll8_0 = load i32, ptr %lg8_0
  %acc70 = mul i32 %acc69, 33
  %acc71 = add i32 %acc70, %ll8_0
  %lg8_1 = getelementptr i32, ptr %sc, i64 1
  %ll8_1 = load i32, ptr %lg8_1
  %acc72 = mul i32 %acc71, 33
  %acc73 = add i32 %acc72, %ll8_1
  %lg8_2 = getelementptr i32, ptr %sc, i64 2
  %ll8_2 = load i32, ptr %lg8_2
  %acc74 = mul i32 %acc73, 33
  %acc75 = add i32 %acc74, %ll8_2
  %lg8_3 = getelementptr i32, ptr %sc, i64 3
  %ll8_3 = load i32, ptr %lg8_3
  %acc76 = mul i32 %acc75, 33
  %acc77 = add i32 %acc76, %ll8_3
  %sp13 = call i32 (ptr, ...) @printf(ptr @vfmt, i8 104, i32 %acc77)
  %rvb = call <2 x i64> @f_bitcast(<4 x i32> %v1)
  store <2 x i64> %rvb, ptr %sc
  %lgb0 = getelementptr i64, ptr %sc, i64 0
  %llb0 = load i64, ptr %lgb0
  %llt0 = trunc i64 %llb0 to i32
  %acc78 = mul i32 %acc77, 33
  %acc79 = add i32 %acc78, %llt0
  %lgb1 = getelementptr i64, ptr %sc, i64 1
  %llb1 = load i64, ptr %lgb1
  %llt1 = trunc i64 %llb1 to i32
  %acc80 = mul i32 %acc79, 33
  %acc81 = add i32 %acc80, %llt1
  %sp14 = call i32 (ptr, ...) @printf(ptr @vfmt, i8 97, i32 %acc81)
  %rvf = call <4 x float> @f_farith(<4 x float> %f1, <4 x float> %f2)
  store <4 x float> %rvf, ptr %sc
  %lgf0 = getelementptr float, ptr %sc, i64 0
  %llf0 = load float, ptr %lgf0
  %llfb0 = bitcast float %llf0 to i32
  %acc82 = mul i32 %acc81, 33
  %acc83 = add i32 %acc82, %llfb0
  %lgf1 = getelementptr float, ptr %sc, i64 1
  %llf1 = load float, ptr %lgf1
  %llfb1 = bitcast float %llf1 to i32
  %acc84 = mul i32 %acc83, 33
  %acc85 = add i32 %acc84, %llfb1
  %lgf2 = getelementptr float, ptr %sc, i64 2
  %llf2 = load float, ptr %lgf2
  %llfb2 = bitcast float %llf2 to i32
  %acc86 = mul i32 %acc85, 33
  %acc87 = add i32 %acc86, %llfb2
  %lgf3 = getelementptr float, ptr %sc, i64 3
  %llf3 = load float, ptr %lgf3
  %llfb3 = bitcast float %llf3 to i32
  %acc88 = mul i32 %acc87, 33
  %acc89 = add i32 %acc88, %llfb3
  %sp15 = call i32 (ptr, ...) @printf(ptr @vfmt, i8 98, i32 %acc89)
  %rvi = call <4 x i1> @f_vicmp(<4 x i32> %v1, <4 x i32> %v2)
  store <4 x i1> %rvi, ptr %sc
  %lgi0 = getelementptr i8, ptr %sc, i64 0
  %lli0 = load i8, ptr %lgi0
  %llz0 = zext i8 %lli0 to i32
  %acc90 = mul i32 %acc89, 33
  %acc91 = add i32 %acc90, %llz0
  %lgi1 = getelementptr i8, ptr %sc, i64 1
  %lli1 = load i8, ptr %lgi1
  %llz1 = zext i8 %lli1 to i32
  %acc92 = mul i32 %acc91, 33
  %acc93 = add i32 %acc92, %llz1
  %lgi2 = getelementptr i8, ptr %sc, i64 2
  %lli2 = load i8, ptr %lgi2
  %llz2 = zext i8 %lli2 to i32
  %acc94 = mul i32 %acc93, 33
  %acc95 = add i32 %acc94, %llz2
  %lgi3 = getelementptr i8, ptr %sc, i64 3
  %lli3 = load i8, ptr %lgi3
  %llz3 = zext i8 %lli3 to i32
  %acc96 = mul i32 %acc95, 33
  %acc97 = add i32 %acc96, %llz3
  %sp16 = call i32 (ptr, ...) @printf(ptr @vfmt, i8 99, i32 %acc97)
  %rvd = call <2 x double> @f_fcast_mix(<4 x i32> %v1)
  store <2 x double> %rvd, ptr %sc
  %lgd0 = getelementptr double, ptr %sc, i64 0
  %lld0 = load double, ptr %lgd0
  %ldb0 = bitcast double %lld0 to i64
  %ldt0 = trunc i64 %ldb0 to i32
  %acc98 = mul i32 %acc97, 33
  %acc99 = add i32 %acc98, %ldt0
  %lgd1 = getelementptr double, ptr %sc, i64 1
  %lld1 = load double, ptr %lgd1
  %ldb1 = bitcast double %lld1 to i64
  %ldt1 = trunc i64 %ldb1 to i32
  %acc100 = mul i32 %acc99, 33
  %acc101 = add i32 %acc100, %ldt1
  %sp17 = call i32 (ptr, ...) @printf(ptr @vfmt, i8 100, i32 %acc101)
  ; vec->scalar bitcast: <2 x i32> (111, 222) -> i64, folded via trunc
  %v2i = load <2 x i32>, ptr @pbuf
  %rvbs = call i64 (<2 x i32>) @f_bc_to_scalar(<2 x i32> %v2i)
  %llbts = trunc i64 %rvbs to i32
  %acc102 = mul i32 %acc101, 33
  %acc103 = add i32 %acc102, %llbts
  %sp18 = call i32 (ptr, ...) @printf(ptr @vfmt, i8 101, i32 %acc103)
  ; scalar->vec bitcast: i64 77 -> <2 x i32> (77, 0), both lanes folded
  %rvbf = call <2 x i32> (i64) @f_bc_from_scalar(i64 77)
  store <2 x i32> %rvbf, ptr %sc
  %lgbs0 = getelementptr i32, ptr %sc, i64 0
  %llbs0 = load i32, ptr %lgbs0
  %lgbs1 = getelementptr i32, ptr %sc, i64 1
  %llbs1 = load i32, ptr %lgbs1
  %acc104 = mul i32 %acc103, 33
  %acc105 = add i32 %acc104, %llbs0
  %acc106 = mul i32 %acc105, 33
  %acc107 = add i32 %acc106, %llbs1
  %sp19 = call i32 (ptr, ...) @printf(ptr @vfmt, i8 102, i32 %acc107)
  ; roundtrip: i64 88 -> <2 x i32> -> i64
  %rvbr = call i64 (i64) @f_bc_roundtrip(i64 88)
  %llbrt = trunc i64 %rvbr to i32
  %acc108 = mul i32 %acc107, 33
  %acc109 = add i32 %acc108, %llbrt
  %sp20 = call i32 (ptr, ...) @printf(ptr @vfmt, i8 103, i32 %acc109)
  ret i32 %acc109
}
