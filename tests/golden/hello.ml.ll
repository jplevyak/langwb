; ModuleID = 'ifa_output'
source_filename = "<langwb-aot>"

@.str.lit = private constant <{ i64, [2 x i8] }> <{ i64 1, [2 x i8] c"\0A\00" }>

define noundef ptr @_CG_f_78_0() {
main_prelude:
  br label %entry

entry:                                            ; preds = %main_prelude
  call void @_CG_wb_emit_dirty_marker()
  call void @_CG_wb_emit_i64(i64 13)
  call void @_CG_wb_emit_raw(ptr getelementptr inbounds (<{ i64, [2 x i8] }>, ptr @.str.lit, i32 0, i32 1, i32 0))
  ret ptr null
}

declare void @_CG_wb_emit_dirty_marker()

declare void @_CG_wb_emit_i64(i64)

declare void @_CG_wb_emit_raw(ptr)

define i32 @main(i32 %argc, ptr %argv) {
entry:
  call void @_CG_gc_init()
  %0 = sext i32 %argc to i64
  call void @_CG_set_argv(i64 %0, ptr %argv)
  %1 = call ptr @_CG_f_78_0()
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
