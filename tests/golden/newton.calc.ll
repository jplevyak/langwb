; ModuleID = 'ifa_output'
source_filename = "<langwb-aot>"

@.str.lit = private constant <{ i64, [2 x i8] }> <{ i64 1, [2 x i8] c"\0A\00" }>

define noundef double @_CG_f_79_0(double noundef %0, i64 noundef %1) {
entry:
  %2 = alloca double, align 8
  store double 0.000000e+00, ptr %2, align 8
  %3 = alloca i64, align 8
  store i64 0, ptr %3, align 8
  %4 = alloca double, align 8
  store double 0.000000e+00, ptr %4, align 8
  store double %0, ptr %2, align 8
  store i64 %1, ptr %3, align 8
  %5 = load i64, ptr %3, align 8
  %eq = icmp eq i64 %5, 0
  br i1 %eq, label %t_edge, label %f_edge

L0:                                               ; preds = %t_edge
  %6 = load double, ptr %2, align 8
  store double %6, ptr %4, align 8
  %7 = load double, ptr %4, align 8
  store double %7, ptr %4, align 8
  br label %L2

L1:                                               ; preds = %f_edge
  %8 = load double, ptr %2, align 8
  %9 = call double @_CG_f_80_1(double %8)
  %10 = fmul double 1.000000e+00, %9
  %11 = load double, ptr %2, align 8
  %12 = fmul double 2.000000e+00, %11
  %13 = fdiv double %10, %12
  %14 = load double, ptr %2, align 8
  %15 = fsub double %14, %13
  %16 = load i64, ptr %3, align 8
  %17 = sub i64 %16, 1
  %18 = call double @_CG_f_79_0(double %15, i64 %17)
  store double %18, ptr %4, align 8
  %19 = load double, ptr %4, align 8
  store double %19, ptr %4, align 8
  br label %L2

L2:                                               ; preds = %L1, %L0
  %20 = load double, ptr %4, align 8
  ret double %20

t_edge:                                           ; preds = %entry
  %21 = load double, ptr %2, align 8
  store double %21, ptr %2, align 8
  br label %L0

f_edge:                                           ; preds = %entry
  %22 = load double, ptr %2, align 8
  store double %22, ptr %2, align 8
  %23 = load i64, ptr %3, align 8
  store i64 %23, ptr %3, align 8
  br label %L1
}

define noundef double @_CG_f_80_1(double noundef %0) {
entry:
  %1 = fmul double %0, %0
  %2 = fsub double %1, 2.000000e+00
  ret double %2
}

define noundef ptr @_CG_f_78_2() {
main_prelude:
  br label %entry

entry:                                            ; preds = %main_prelude
  %0 = call double @_CG_f_79_0(double 1.000000e+00, i64 6)
  %pr_beg = call ptr @_CG_wb_print_begin()
  call void @_CG_wb_emit_f64(double %0)
  %pr_end = call i64 @_CG_wb_print_end(ptr %pr_beg, i64 1)
  %1 = fmul double %0, %0
  call void @_CG_wb_emit_dirty_marker()
  call void @_CG_wb_emit_f64(double %1)
  call void @_CG_wb_emit_raw(ptr getelementptr inbounds (<{ i64, [2 x i8] }>, ptr @.str.lit, i32 0, i32 1, i32 0))
  ret ptr null
}

declare ptr @_CG_wb_print_begin()

declare void @_CG_wb_emit_f64(double)

declare i64 @_CG_wb_print_end(ptr, i64)

declare void @_CG_wb_emit_dirty_marker()

declare void @_CG_wb_emit_raw(ptr)

define i32 @main(i32 %argc, ptr %argv) {
entry:
  call void @_CG_gc_init()
  %0 = sext i32 %argc to i64
  call void @_CG_set_argv(i64 %0, ptr %argv)
  %1 = call ptr @_CG_f_78_2()
  call void @_CG_event_loop_run(ptr null)
  ret i32 0
}

declare void @_CG_gc_init()

declare void @_CG_set_argv(i64, ptr)

declare void @_CG_event_loop_run(ptr)

!llvm.module.flags = !{!0, !1, !2}
!llvm.dbg.cu = !{!3}

!0 = !{i32 8, !"PIC Level", i32 2}
!1 = !{i32 7, !"PIE Level", i32 0}
!2 = !{i32 2, !"Debug Info Version", i32 3}
!3 = distinct !DICompileUnit(language: DW_LANG_C, file: !4, producer: "ifa-compiler", isOptimized: false, runtimeVersion: 0, emissionKind: FullDebug)
!4 = !DIFile(filename: "<langwb-aot>", directory: ".")
