; ModuleID = 'ifa_output'
source_filename = "<langwb-aot>"

%_CG_TypeObject = type { i32, ptr, ptr }
%"File::File.101" = type { ptr, ptr }
%"Log::Log.104" = type { ptr, ptr, i64 }
%"List::Cons.111" = type { ptr, ptr, ptr }
%closure.633 = type { ptr, ptr }
%"Box::Box.115" = type { ptr, ptr }
%"List::Nil.108" = type { ptr, i64 }

@g.__nullary_Nil = internal global ptr null
@"g.File::File" = internal global ptr null
@"g.Log::Log" = internal global ptr null
@"g.List::Cons" = internal global ptr null
@"g.List::Nil" = internal global ptr null
@"g.Box::Box" = internal global ptr null
@.str.lit = private constant <{ i64, [7 x i8] }> <{ i64 6, [7 x i8] c"close \00" }>
@.str.lit.1 = private constant <{ i64, [6 x i8] }> <{ i64 5, [6 x i8] c"open \00" }>
@"_CG_class_File::File_101" = internal global %_CG_TypeObject { i32 0, ptr getelementptr inbounds (<{ i64, [11 x i8] }>, ptr @.str.lit.2, i32 0, i32 1, i32 0), ptr @"_CG_class_File::File_101" }
@.str.lit.2 = private constant <{ i64, [11 x i8] }> <{ i64 10, [11 x i8] c"File::File\00" }>
@"_CG_type_File::File_101" = internal global %_CG_TypeObject { i32 0, ptr getelementptr inbounds (<{ i64, [11 x i8] }>, ptr @.str.lit.2, i32 0, i32 1, i32 0), ptr @"_CG_class_File::File_101" }
@.str.lit.3 = private constant <{ i64, [5 x i8] }> <{ i64 4, [5 x i8] c"  > \00" }>
@.str.lit.4 = private constant <{ i64, [3 x i8] }> <{ i64 2, [3 x i8] c".1\00" }>
@"_CG_class_Log::Log_104" = internal global %_CG_TypeObject { i32 0, ptr getelementptr inbounds (<{ i64, [9 x i8] }>, ptr @.str.lit.5, i32 0, i32 1, i32 0), ptr @"_CG_class_Log::Log_104" }
@.str.lit.5 = private constant <{ i64, [9 x i8] }> <{ i64 8, [9 x i8] c"Log::Log\00" }>
@"_CG_type_Log::Log_104" = internal global %_CG_TypeObject { i32 0, ptr getelementptr inbounds (<{ i64, [9 x i8] }>, ptr @.str.lit.5, i32 0, i32 1, i32 0), ptr @"_CG_class_Log::Log_104" }
@"_CG_class_List::Cons_111" = internal global %_CG_TypeObject { i32 0, ptr getelementptr inbounds (<{ i64, [11 x i8] }>, ptr @.str.lit.6, i32 0, i32 1, i32 0), ptr @"_CG_class_List::Cons_111" }
@.str.lit.6 = private constant <{ i64, [11 x i8] }> <{ i64 10, [11 x i8] c"List::Cons\00" }>
@"_CG_type_List::Cons_111" = internal global %_CG_TypeObject { i32 0, ptr getelementptr inbounds (<{ i64, [11 x i8] }>, ptr @.str.lit.6, i32 0, i32 1, i32 0), ptr @"_CG_class_List::Cons_111" }
@"_CG_class_List::Nil_108" = internal global %_CG_TypeObject { i32 0, ptr getelementptr inbounds (<{ i64, [10 x i8] }>, ptr @.str.lit.7, i32 0, i32 1, i32 0), ptr @"_CG_class_List::Nil_108" }
@.str.lit.7 = private constant <{ i64, [10 x i8] }> <{ i64 9, [10 x i8] c"List::Nil\00" }>
@"_CG_type_List::Nil_108" = internal global %_CG_TypeObject { i32 0, ptr getelementptr inbounds (<{ i64, [10 x i8] }>, ptr @.str.lit.7, i32 0, i32 1, i32 0), ptr @"_CG_class_List::Nil_108" }
@.str.lit.8 = private constant <{ i64, [2 x i8] }> <{ i64 1, [2 x i8] c"a\00" }>
@.str.lit.9 = private constant <{ i64, [4 x i8] }> <{ i64 3, [4 x i8] c"log\00" }>
@.str.lit.10 = private constant <{ i64, [4 x i8] }> <{ i64 3, [4 x i8] c"one\00" }>
@.str.lit.11 = private constant <{ i64, [4 x i8] }> <{ i64 3, [4 x i8] c"two\00" }>
@.str.lit.12 = private constant <{ i64, [3 x i8] }> <{ i64 2, [3 x i8] c"a2\00" }>
@.str.lit.13 = private constant <{ i64, [4 x i8] }> <{ i64 3, [4 x i8] c"tmp\00" }>
@.str.lit.14 = private constant <{ i64, [2 x i8] }> <{ i64 1, [2 x i8] c"x\00" }>
@.str.lit.15 = private constant <{ i64, [2 x i8] }> <{ i64 1, [2 x i8] c"y\00" }>
@.str.lit.16 = private constant <{ i64, [2 x i8] }> <{ i64 1, [2 x i8] c"p\00" }>
@.str.lit.17 = private constant <{ i64, [2 x i8] }> <{ i64 1, [2 x i8] c"q\00" }>
@.str.lit.18 = private constant <{ i64, [6 x i8] }> <{ i64 5, [6 x i8] c"took \00" }>
@.str.lit.19 = private constant <{ i64, [12 x i8] }> <{ i64 11, [12 x i8] c"thrown away\00" }>
@.str.lit.20 = private constant <{ i64, [7 x i8] }> <{ i64 6, [7 x i8] c"in box\00" }>
@"_CG_class_Box::Box_115" = internal global %_CG_TypeObject { i32 0, ptr getelementptr inbounds (<{ i64, [9 x i8] }>, ptr @.str.lit.21, i32 0, i32 1, i32 0), ptr @"_CG_class_Box::Box_115" }
@.str.lit.21 = private constant <{ i64, [9 x i8] }> <{ i64 8, [9 x i8] c"Box::Box\00" }>
@"_CG_type_Box::Box_115" = internal global %_CG_TypeObject { i32 0, ptr getelementptr inbounds (<{ i64, [9 x i8] }>, ptr @.str.lit.21, i32 0, i32 1, i32 0), ptr @"_CG_class_Box::Box_115" }
@.str.lit.22 = private constant <{ i64, [6 x i8] }> <{ i64 5, [6 x i8] c"boxed\00" }>
@.str.lit.23 = private constant <{ i64, [9 x i8] }> <{ i64 8, [9 x i8] c"captured\00" }>
@.str.lit.24 = private constant <{ i64, [5 x i8] }> <{ i64 4, [5 x i8] c"kept\00" }>
@.str.lit.25 = private constant <{ i64, [12 x i8] }> <{ i64 11, [12 x i8] c"end of main\00" }>
@.str.lit.26 = private constant <{ i64, [2 x i8] }> <{ i64 1, [2 x i8] c"\0A\00" }>

define noundef i64 @_CG_f_118_0(ptr noundef %0) {
entry:
  %1 = getelementptr inbounds nuw %"File::File.101", ptr %0, i32 0, i32 1
  %2 = load ptr, ptr %1, align 8
  %strcall = call ptr @_CG_wb_str_concat(ptr getelementptr inbounds (<{ i64, [7 x i8] }>, ptr @.str.lit, i32 0, i32 1, i32 0), ptr %2)
  %pr_beg = call ptr @_CG_wb_print_begin()
  call void @_CG_wb_emit_str_unquoted(ptr %strcall)
  %pr_end = call i64 @_CG_wb_print_end(ptr %pr_beg, i64 1)
  %fprim = call i64 @_CG_wb_unref(ptr %strcall)
  ret i64 0
}

define noundef ptr @_CG_f_119_1(ptr noundef %0) {
entry:
  %strcall = call ptr @_CG_wb_str_concat(ptr getelementptr inbounds (<{ i64, [6 x i8] }>, ptr @.str.lit.1, i32 0, i32 1, i32 0), ptr %0)
  %pr_beg = call ptr @_CG_wb_print_begin()
  call void @_CG_wb_emit_str_unquoted(ptr %strcall)
  %pr_end = call i64 @_CG_wb_print_end(ptr %pr_beg, i64 1)
  %fprim = call i64 @_CG_wb_unref(ptr %strcall)
  %fprim1 = call i64 @_CG_wb_retain(ptr %0)
  %new = call ptr @_CG_wb_alloc(i64 16, i64 3)
  %1 = getelementptr inbounds nuw %"File::File.101", ptr %new, i32 0, i32 0
  store ptr @"_CG_type_File::File_101", ptr %1, align 8
  %2 = getelementptr inbounds nuw %"File::File.101", ptr %new, i32 0, i32 1
  store ptr %0, ptr %2, align 8
  ret ptr %new
}

define noundef ptr @_CG_f_120_2(ptr noundef %0) {
entry:
  %1 = getelementptr inbounds nuw %"File::File.101", ptr %0, i32 0, i32 1
  %2 = load ptr, ptr %1, align 8
  %fprim = call i64 @_CG_wb_retain(ptr %2)
  ret ptr %2
}

define noundef i64 @_CG_f_121_3(ptr noundef %0, ptr noundef %1) {
entry:
  %strcall = call ptr @_CG_wb_str_concat(ptr getelementptr inbounds (<{ i64, [5 x i8] }>, ptr @.str.lit.3, i32 0, i32 1, i32 0), ptr %1)
  %pr_beg = call ptr @_CG_wb_print_begin()
  call void @_CG_wb_emit_str_unquoted(ptr %strcall)
  %pr_end = call i64 @_CG_wb_print_end(ptr %pr_beg, i64 1)
  %fprim = call i64 @_CG_wb_unref(ptr %strcall)
  ret i64 0
}

define noundef ptr @_CG_f_122_4(ptr noundef %0) {
entry:
  %1 = getelementptr inbounds nuw %"File::File.101", ptr %0, i32 0, i32 1
  %2 = load ptr, ptr %1, align 8
  %strcall = call ptr @_CG_wb_str_concat(ptr %2, ptr getelementptr inbounds (<{ i64, [3 x i8] }>, ptr @.str.lit.4, i32 0, i32 1, i32 0))
  %3 = call ptr @_CG_f_119_1(ptr %strcall)
  %fprim = call i64 @_CG_wb_unref(ptr %strcall)
  ret ptr %3
}

define noundef ptr @_CG_f_123_5(ptr noundef %0) {
entry:
  %new = call ptr @_CG_wb_alloc(i64 24, i64 3)
  %1 = getelementptr inbounds nuw %"Log::Log.104", ptr %new, i32 0, i32 0
  store ptr @"_CG_type_Log::Log_104", ptr %1, align 8
  %2 = getelementptr inbounds nuw %"Log::Log.104", ptr %new, i32 0, i32 1
  store ptr %0, ptr %2, align 8
  ret ptr %new
}

define noundef i64 @_CG_f_201_6(ptr noundef %0) {
entry:
  %1 = call i64 @_CG_f_118_0(ptr %0)
  %2 = getelementptr inbounds nuw %"File::File.101", ptr %0, i32 0, i32 1
  %3 = load ptr, ptr %2, align 8
  %fprim = call i64 @_CG_wb_unref(ptr %3)
  %fprim1 = call i64 @_CG_wb_free(ptr %0)
  ret i64 0
}

define noundef i64 @_CG_f_124_7(ptr noundef %0) {
entry:
  %1 = call i64 @_CG_f_201_6(ptr %0)
  ret i64 0
}

define noundef ptr @_CG_f_125_8(ptr noundef %0) {
entry:
  %1 = alloca ptr, align 8
  store ptr null, ptr %1, align 8
  %2 = alloca ptr, align 8
  store ptr null, ptr %2, align 8
  %3 = alloca ptr, align 8
  store ptr null, ptr %3, align 8
  store ptr %0, ptr %1, align 8
  %4 = load ptr, ptr %1, align 8
  %5 = load ptr, ptr %1, align 8
  store ptr %5, ptr %1, align 8
  br label %L4

L4:                                               ; preds = %entry
  %6 = load ptr, ptr %1, align 8
  store ptr %6, ptr %1, align 8
  br label %L0

L0:                                               ; preds = %L4
  %7 = load ptr, ptr %1, align 8
  %8 = getelementptr inbounds nuw %"List::Cons.111", ptr %7, i32 0, i32 2
  %9 = load ptr, ptr %8, align 8
  %10 = load ptr, ptr %1, align 8
  %11 = getelementptr inbounds nuw %"List::Cons.111", ptr %10, i32 0, i32 1
  %12 = load ptr, ptr %11, align 8
  %13 = getelementptr inbounds nuw %"File::File.101", ptr %12, i32 0, i32 1
  %14 = load ptr, ptr %13, align 8
  %fprim = call i64 @_CG_wb_retain(ptr %14)
  store ptr %14, ptr %2, align 8
  %15 = load ptr, ptr %2, align 8
  store ptr %15, ptr %2, align 8
  br label %L2

L2:                                               ; preds = %L0
  %16 = load ptr, ptr %2, align 8
  store ptr %16, ptr %3, align 8
  %17 = load ptr, ptr %3, align 8
  store ptr %17, ptr %3, align 8
  br label %L5

L5:                                               ; preds = %L2
  %18 = load ptr, ptr %3, align 8
  ret ptr %18
}

define noundef i64 @_CG_f_126_9(ptr noundef %0) {
entry:
  %1 = getelementptr inbounds nuw %closure.633, ptr %0, i32 0, i32 1
  %clo_arg = load ptr, ptr %1, align 8
  %2 = call i64 @_CG_f_418_17(ptr %clo_arg)
  %fprim = call i64 @_CG_wb_free(ptr %0)
  ret i64 0
}

define noundef i64 @_CG_f_260_10(ptr noundef %0) {
entry:
  %1 = call i64 @_CG_f_118_0(ptr %0)
  %2 = getelementptr inbounds nuw %"File::File.101", ptr %0, i32 0, i32 1
  %3 = load ptr, ptr %2, align 8
  %fprim = call i64 @_CG_wb_unref(ptr %3)
  %fprim1 = call i64 @_CG_wb_free(ptr %0)
  ret i64 0
}

define noundef i64 @_CG_f_256_11(ptr noundef %0) {
entry:
  %1 = alloca ptr, align 8
  store ptr null, ptr %1, align 8
  store ptr %0, ptr %1, align 8
  %2 = load ptr, ptr %1, align 8
  %classtag = load ptr, ptr %2, align 8
  %isocmp = icmp eq ptr %classtag, @"_CG_type_List::Cons_111"
  %3 = or i1 false, %isocmp
  br i1 %3, label %t_edge, label %f_edge

L15:                                              ; preds = %t_edge
  %4 = load ptr, ptr %1, align 8
  %5 = getelementptr inbounds nuw %"List::Cons.111", ptr %4, i32 0, i32 1
  %6 = load ptr, ptr %5, align 8
  %7 = load ptr, ptr %1, align 8
  store ptr %7, ptr %1, align 8
  br label %L6

L16:                                              ; preds = %f_edge
  br label %L17

L17:                                              ; preds = %L16, %L14
  ret i64 0

L6:                                               ; preds = %L15
  %8 = load ptr, ptr %1, align 8
  %9 = getelementptr inbounds nuw %"List::Cons.111", ptr %8, i32 0, i32 1
  %10 = load ptr, ptr %9, align 8
  %11 = call i64 @_CG_f_260_10(ptr %10)
  %12 = load ptr, ptr %1, align 8
  store ptr %12, ptr %1, align 8
  br label %L8

L8:                                               ; preds = %L6
  %13 = load ptr, ptr %1, align 8
  %14 = getelementptr inbounds nuw %"List::Cons.111", ptr %13, i32 0, i32 2
  %15 = load ptr, ptr %14, align 8
  %classtag1 = load ptr, ptr %15, align 8
  %isocmp2 = icmp eq ptr %classtag1, @"_CG_type_List::Cons_111"
  %16 = or i1 false, %isocmp2
  br i1 %16, label %t_edge3, label %f_edge4

L12:                                              ; preds = %t_edge3
  %17 = load ptr, ptr %1, align 8
  %18 = getelementptr inbounds nuw %"List::Cons.111", ptr %17, i32 0, i32 2
  %19 = load ptr, ptr %18, align 8
  %20 = call i64 @_CG_f_256_11(ptr %19)
  %21 = load ptr, ptr %1, align 8
  store ptr %21, ptr %1, align 8
  br label %L14

L13:                                              ; preds = %f_edge4
  %22 = load ptr, ptr %1, align 8
  %23 = getelementptr inbounds nuw %"List::Cons.111", ptr %22, i32 0, i32 2
  %24 = load ptr, ptr %23, align 8
  %classtag5 = load ptr, ptr %24, align 8
  %isocmp6 = icmp eq ptr %classtag5, @"_CG_type_List::Nil_108"
  %25 = or i1 false, %isocmp6
  br i1 %25, label %t_edge7, label %f_edge8

L9:                                               ; preds = %t_edge7
  %26 = load ptr, ptr %1, align 8
  %27 = getelementptr inbounds nuw %"List::Cons.111", ptr %26, i32 0, i32 2
  %28 = load ptr, ptr %27, align 8
  %29 = call i64 @_CG_f_256_11(ptr %28)
  %30 = load ptr, ptr %1, align 8
  store ptr %30, ptr %1, align 8
  br label %L11

L10:                                              ; preds = %f_edge8
  %31 = load ptr, ptr %1, align 8
  store ptr %31, ptr %1, align 8
  br label %L11

L11:                                              ; preds = %L10, %L9
  %32 = load ptr, ptr %1, align 8
  store ptr %32, ptr %1, align 8
  br label %L14

L14:                                              ; preds = %L11, %L12
  %33 = load ptr, ptr %1, align 8
  %fprim = call i64 @_CG_wb_free(ptr %33)
  br label %L17

t_edge:                                           ; preds = %entry
  %34 = load ptr, ptr %1, align 8
  store ptr %34, ptr %1, align 8
  br label %L15

f_edge:                                           ; preds = %entry
  br label %L16

t_edge3:                                          ; preds = %L8
  %35 = load ptr, ptr %1, align 8
  store ptr %35, ptr %1, align 8
  br label %L12

f_edge4:                                          ; preds = %L8
  %36 = load ptr, ptr %1, align 8
  store ptr %36, ptr %1, align 8
  br label %L13

t_edge7:                                          ; preds = %L13
  %37 = load ptr, ptr %1, align 8
  store ptr %37, ptr %1, align 8
  br label %L9

f_edge8:                                          ; preds = %L13
  %38 = load ptr, ptr %1, align 8
  store ptr %38, ptr %1, align 8
  br label %L10
}

define noundef ptr @_CG_f_127_12(ptr noundef %0) {
entry:
  %1 = alloca ptr, align 8
  store ptr null, ptr %1, align 8
  %2 = alloca ptr, align 8
  store ptr null, ptr %2, align 8
  %3 = alloca ptr, align 8
  store ptr null, ptr %3, align 8
  store ptr %0, ptr %1, align 8
  %4 = load ptr, ptr %1, align 8
  %5 = load ptr, ptr %1, align 8
  store ptr %5, ptr %1, align 8
  br label %L22

L22:                                              ; preds = %entry
  %6 = load ptr, ptr %1, align 8
  store ptr %6, ptr %1, align 8
  br label %L18

L18:                                              ; preds = %L22
  %7 = load ptr, ptr %1, align 8
  %8 = getelementptr inbounds nuw %"List::Cons.111", ptr %7, i32 0, i32 2
  %9 = load ptr, ptr %8, align 8
  %10 = load ptr, ptr %1, align 8
  %11 = getelementptr inbounds nuw %"List::Cons.111", ptr %10, i32 0, i32 1
  %12 = load ptr, ptr %11, align 8
  %13 = call i64 @_CG_f_256_11(ptr %9)
  store ptr %12, ptr %2, align 8
  %14 = load ptr, ptr %2, align 8
  store ptr %14, ptr %2, align 8
  %15 = load ptr, ptr %1, align 8
  store ptr %15, ptr %1, align 8
  br label %L20

L20:                                              ; preds = %L18
  %16 = load ptr, ptr %2, align 8
  store ptr %16, ptr %3, align 8
  %17 = load ptr, ptr %3, align 8
  store ptr %17, ptr %3, align 8
  %18 = load ptr, ptr %1, align 8
  store ptr %18, ptr %1, align 8
  br label %L23

L23:                                              ; preds = %L20
  %19 = load ptr, ptr %3, align 8
  %20 = load ptr, ptr %1, align 8
  %fprim = call i64 @_CG_wb_free(ptr %20)
  ret ptr %19
}

define noundef i64 @_CG_f_317_13(ptr noundef %0) {
entry:
  %1 = call i64 @_CG_f_118_0(ptr %0)
  %2 = getelementptr inbounds nuw %"File::File.101", ptr %0, i32 0, i32 1
  %3 = load ptr, ptr %2, align 8
  %fprim = call i64 @_CG_wb_unref(ptr %3)
  %fprim1 = call i64 @_CG_wb_free(ptr %0)
  ret i64 0
}

define noundef i64 @_CG_f_331_14(ptr noundef %0) {
entry:
  %1 = call i64 @_CG_f_118_0(ptr %0)
  %2 = getelementptr inbounds nuw %"File::File.101", ptr %0, i32 0, i32 1
  %3 = load ptr, ptr %2, align 8
  %fprim = call i64 @_CG_wb_unref(ptr %3)
  %fprim1 = call i64 @_CG_wb_free(ptr %0)
  ret i64 0
}

define noundef i64 @_CG_f_385_15(ptr noundef %0) {
entry:
  %1 = call i64 @_CG_f_118_0(ptr %0)
  %2 = getelementptr inbounds nuw %"File::File.101", ptr %0, i32 0, i32 1
  %3 = load ptr, ptr %2, align 8
  %fprim = call i64 @_CG_wb_unref(ptr %3)
  %fprim1 = call i64 @_CG_wb_free(ptr %0)
  ret i64 0
}

define noundef i64 @_CG_f_404_16(ptr noundef %0) {
entry:
  %1 = call i64 @_CG_f_118_0(ptr %0)
  %2 = getelementptr inbounds nuw %"File::File.101", ptr %0, i32 0, i32 1
  %3 = load ptr, ptr %2, align 8
  %fprim = call i64 @_CG_wb_unref(ptr %3)
  %fprim1 = call i64 @_CG_wb_free(ptr %0)
  ret i64 0
}

define noundef i64 @_CG_f_418_17(ptr noundef %0) {
entry:
  %1 = call i64 @_CG_f_124_7(ptr %0)
  ret i64 0
}

define noundef i64 @_CG_f_441_18(ptr noundef %0) {
entry:
  %1 = call i64 @_CG_f_118_0(ptr %0)
  %2 = getelementptr inbounds nuw %"File::File.101", ptr %0, i32 0, i32 1
  %3 = load ptr, ptr %2, align 8
  %fprim = call i64 @_CG_wb_unref(ptr %3)
  %fprim1 = call i64 @_CG_wb_free(ptr %0)
  ret i64 0
}

define noundef i64 @_CG_f_455_19(ptr noundef %0) {
entry:
  %1 = call i64 @_CG_f_118_0(ptr %0)
  %2 = getelementptr inbounds nuw %"File::File.101", ptr %0, i32 0, i32 1
  %3 = load ptr, ptr %2, align 8
  %fprim = call i64 @_CG_wb_unref(ptr %3)
  %fprim1 = call i64 @_CG_wb_free(ptr %0)
  ret i64 0
}

define noundef i64 @_CG_f_451_20(ptr noundef %0) {
entry:
  %1 = alloca ptr, align 8
  store ptr null, ptr %1, align 8
  store ptr %0, ptr %1, align 8
  %2 = load ptr, ptr %1, align 8
  %3 = getelementptr inbounds nuw %"Box::Box.115", ptr %2, i32 0, i32 1
  %4 = load ptr, ptr %3, align 8
  %5 = load ptr, ptr %1, align 8
  store ptr %5, ptr %1, align 8
  br label %L24

L24:                                              ; preds = %entry
  %6 = load ptr, ptr %1, align 8
  %7 = getelementptr inbounds nuw %"Box::Box.115", ptr %6, i32 0, i32 1
  %8 = load ptr, ptr %7, align 8
  %9 = call i64 @_CG_f_455_19(ptr %8)
  %10 = load ptr, ptr %1, align 8
  store ptr %10, ptr %1, align 8
  br label %L26

L26:                                              ; preds = %L24
  %11 = load ptr, ptr %1, align 8
  %fprim = call i64 @_CG_wb_free(ptr %11)
  ret i64 0
}

define noundef i64 @_CG_f_471_21(ptr noundef %0) {
entry:
  %1 = call i64 @_CG_f_118_0(ptr %0)
  %2 = getelementptr inbounds nuw %"File::File.101", ptr %0, i32 0, i32 1
  %3 = load ptr, ptr %2, align 8
  %fprim = call i64 @_CG_wb_unref(ptr %3)
  %fprim1 = call i64 @_CG_wb_free(ptr %0)
  ret i64 0
}

define noundef i64 @_CG_f_485_22(ptr noundef %0) {
entry:
  %1 = call i64 @_CG_f_118_0(ptr %0)
  %2 = getelementptr inbounds nuw %"File::File.101", ptr %0, i32 0, i32 1
  %3 = load ptr, ptr %2, align 8
  %fprim = call i64 @_CG_wb_unref(ptr %3)
  %fprim1 = call i64 @_CG_wb_free(ptr %0)
  ret i64 0
}

define noundef i64 @_CG_f_493_23(ptr noundef %0) {
entry:
  %1 = alloca ptr, align 8
  store ptr null, ptr %1, align 8
  store ptr %0, ptr %1, align 8
  %2 = load ptr, ptr %1, align 8
  %classtag = load ptr, ptr %2, align 8
  %isocmp = icmp eq ptr %classtag, @"_CG_type_List::Cons_111"
  %3 = or i1 false, %isocmp
  br i1 %3, label %t_edge, label %f_edge

L36:                                              ; preds = %t_edge
  %4 = load ptr, ptr %1, align 8
  %5 = getelementptr inbounds nuw %"List::Cons.111", ptr %4, i32 0, i32 1
  %6 = load ptr, ptr %5, align 8
  %7 = load ptr, ptr %1, align 8
  store ptr %7, ptr %1, align 8
  br label %L27

L37:                                              ; preds = %f_edge
  br label %L38

L38:                                              ; preds = %L37, %L35
  ret i64 0

L27:                                              ; preds = %L36
  %8 = load ptr, ptr %1, align 8
  %9 = getelementptr inbounds nuw %"List::Cons.111", ptr %8, i32 0, i32 1
  %10 = load ptr, ptr %9, align 8
  %11 = call i64 @_CG_f_485_22(ptr %10)
  %12 = load ptr, ptr %1, align 8
  store ptr %12, ptr %1, align 8
  br label %L29

L29:                                              ; preds = %L27
  %13 = load ptr, ptr %1, align 8
  %14 = getelementptr inbounds nuw %"List::Cons.111", ptr %13, i32 0, i32 2
  %15 = load ptr, ptr %14, align 8
  %classtag1 = load ptr, ptr %15, align 8
  %isocmp2 = icmp eq ptr %classtag1, @"_CG_type_List::Cons_111"
  %16 = or i1 false, %isocmp2
  br i1 %16, label %t_edge3, label %f_edge4

L33:                                              ; preds = %t_edge3
  %17 = load ptr, ptr %1, align 8
  %18 = getelementptr inbounds nuw %"List::Cons.111", ptr %17, i32 0, i32 2
  %19 = load ptr, ptr %18, align 8
  %20 = call i64 @_CG_f_493_23(ptr %19)
  %21 = load ptr, ptr %1, align 8
  store ptr %21, ptr %1, align 8
  br label %L35

L34:                                              ; preds = %f_edge4
  %22 = load ptr, ptr %1, align 8
  %23 = getelementptr inbounds nuw %"List::Cons.111", ptr %22, i32 0, i32 2
  %24 = load ptr, ptr %23, align 8
  %classtag5 = load ptr, ptr %24, align 8
  %isocmp6 = icmp eq ptr %classtag5, @"_CG_type_List::Nil_108"
  %25 = or i1 false, %isocmp6
  br i1 %25, label %t_edge7, label %f_edge8

L30:                                              ; preds = %t_edge7
  %26 = load ptr, ptr %1, align 8
  %27 = getelementptr inbounds nuw %"List::Cons.111", ptr %26, i32 0, i32 2
  %28 = load ptr, ptr %27, align 8
  %29 = call i64 @_CG_f_493_23(ptr %28)
  %30 = load ptr, ptr %1, align 8
  store ptr %30, ptr %1, align 8
  br label %L32

L31:                                              ; preds = %f_edge8
  %31 = load ptr, ptr %1, align 8
  store ptr %31, ptr %1, align 8
  br label %L32

L32:                                              ; preds = %L31, %L30
  %32 = load ptr, ptr %1, align 8
  store ptr %32, ptr %1, align 8
  br label %L35

L35:                                              ; preds = %L32, %L33
  %33 = load ptr, ptr %1, align 8
  %fprim = call i64 @_CG_wb_free(ptr %33)
  br label %L38

t_edge:                                           ; preds = %entry
  %34 = load ptr, ptr %1, align 8
  store ptr %34, ptr %1, align 8
  br label %L36

f_edge:                                           ; preds = %entry
  br label %L37

t_edge3:                                          ; preds = %L29
  %35 = load ptr, ptr %1, align 8
  store ptr %35, ptr %1, align 8
  br label %L33

f_edge4:                                          ; preds = %L29
  %36 = load ptr, ptr %1, align 8
  store ptr %36, ptr %1, align 8
  br label %L34

t_edge7:                                          ; preds = %L34
  %37 = load ptr, ptr %1, align 8
  store ptr %37, ptr %1, align 8
  br label %L30

f_edge8:                                          ; preds = %L34
  %38 = load ptr, ptr %1, align 8
  store ptr %38, ptr %1, align 8
  br label %L31
}

define noundef i64 @_CG_f_481_24(ptr noundef %0) {
entry:
  %1 = alloca ptr, align 8
  store ptr null, ptr %1, align 8
  store ptr %0, ptr %1, align 8
  %2 = load ptr, ptr %1, align 8
  %3 = getelementptr inbounds nuw %"List::Cons.111", ptr %2, i32 0, i32 1
  %4 = load ptr, ptr %3, align 8
  %5 = load ptr, ptr %1, align 8
  store ptr %5, ptr %1, align 8
  br label %L39

L39:                                              ; preds = %entry
  %6 = load ptr, ptr %1, align 8
  %7 = getelementptr inbounds nuw %"List::Cons.111", ptr %6, i32 0, i32 1
  %8 = load ptr, ptr %7, align 8
  %9 = call i64 @_CG_f_485_22(ptr %8)
  %10 = load ptr, ptr %1, align 8
  store ptr %10, ptr %1, align 8
  br label %L41

L41:                                              ; preds = %L39
  %11 = load ptr, ptr %1, align 8
  %12 = getelementptr inbounds nuw %"List::Cons.111", ptr %11, i32 0, i32 2
  %13 = load ptr, ptr %12, align 8
  %classtag = load ptr, ptr %13, align 8
  %isocmp = icmp eq ptr %classtag, @"_CG_type_List::Cons_111"
  %14 = or i1 false, %isocmp
  br i1 %14, label %t_edge, label %f_edge

L45:                                              ; preds = %t_edge
  %15 = load ptr, ptr %1, align 8
  %16 = getelementptr inbounds nuw %"List::Cons.111", ptr %15, i32 0, i32 2
  %17 = load ptr, ptr %16, align 8
  %18 = call i64 @_CG_f_493_23(ptr %17)
  %19 = load ptr, ptr %1, align 8
  store ptr %19, ptr %1, align 8
  br label %L47

L46:                                              ; preds = %f_edge
  %20 = load ptr, ptr %1, align 8
  %21 = getelementptr inbounds nuw %"List::Cons.111", ptr %20, i32 0, i32 2
  %22 = load ptr, ptr %21, align 8
  %classtag1 = load ptr, ptr %22, align 8
  %isocmp2 = icmp eq ptr %classtag1, @"_CG_type_List::Nil_108"
  %23 = or i1 false, %isocmp2
  br i1 %23, label %t_edge3, label %f_edge4

L42:                                              ; preds = %t_edge3
  %24 = load ptr, ptr %1, align 8
  %25 = getelementptr inbounds nuw %"List::Cons.111", ptr %24, i32 0, i32 2
  %26 = load ptr, ptr %25, align 8
  %27 = call i64 @_CG_f_493_23(ptr %26)
  %28 = load ptr, ptr %1, align 8
  store ptr %28, ptr %1, align 8
  br label %L44

L43:                                              ; preds = %f_edge4
  %29 = load ptr, ptr %1, align 8
  store ptr %29, ptr %1, align 8
  br label %L44

L44:                                              ; preds = %L43, %L42
  %30 = load ptr, ptr %1, align 8
  store ptr %30, ptr %1, align 8
  br label %L47

L47:                                              ; preds = %L44, %L45
  %31 = load ptr, ptr %1, align 8
  %fprim = call i64 @_CG_wb_free(ptr %31)
  ret i64 0

t_edge:                                           ; preds = %L41
  %32 = load ptr, ptr %1, align 8
  store ptr %32, ptr %1, align 8
  br label %L45

f_edge:                                           ; preds = %L41
  %33 = load ptr, ptr %1, align 8
  store ptr %33, ptr %1, align 8
  br label %L46

t_edge3:                                          ; preds = %L46
  %34 = load ptr, ptr %1, align 8
  store ptr %34, ptr %1, align 8
  br label %L42

f_edge4:                                          ; preds = %L46
  %35 = load ptr, ptr %1, align 8
  store ptr %35, ptr %1, align 8
  br label %L43
}

define noundef i64 @_CG_f_537_25(ptr noundef %0) {
entry:
  %1 = call i64 @_CG_f_118_0(ptr %0)
  %2 = getelementptr inbounds nuw %"File::File.101", ptr %0, i32 0, i32 1
  %3 = load ptr, ptr %2, align 8
  %fprim = call i64 @_CG_wb_unref(ptr %3)
  %fprim1 = call i64 @_CG_wb_free(ptr %0)
  ret i64 0
}

define noundef i64 @_CG_f_533_26(ptr noundef %0) {
entry:
  %1 = alloca ptr, align 8
  store ptr null, ptr %1, align 8
  store ptr %0, ptr %1, align 8
  %2 = load ptr, ptr %1, align 8
  %3 = getelementptr inbounds nuw %"Log::Log.104", ptr %2, i32 0, i32 1
  %4 = load ptr, ptr %3, align 8
  %5 = load ptr, ptr %1, align 8
  store ptr %5, ptr %1, align 8
  br label %L48

L48:                                              ; preds = %entry
  %6 = load ptr, ptr %1, align 8
  %7 = getelementptr inbounds nuw %"Log::Log.104", ptr %6, i32 0, i32 1
  %8 = load ptr, ptr %7, align 8
  %9 = call i64 @_CG_f_537_25(ptr %8)
  %10 = load ptr, ptr %1, align 8
  store ptr %10, ptr %1, align 8
  br label %L50

L50:                                              ; preds = %L48
  %11 = load ptr, ptr %1, align 8
  %fprim = call i64 @_CG_wb_free(ptr %11)
  ret i64 0
}

define noundef i64 @_CG_f_553_27(ptr noundef %0) {
entry:
  %1 = call i64 @_CG_f_118_0(ptr %0)
  %2 = getelementptr inbounds nuw %"File::File.101", ptr %0, i32 0, i32 1
  %3 = load ptr, ptr %2, align 8
  %fprim = call i64 @_CG_wb_unref(ptr %3)
  %fprim1 = call i64 @_CG_wb_free(ptr %0)
  ret i64 0
}

define noundef i64 @_CG_f_292_28() {
entry:
  %0 = call ptr @_CG_f_119_1(ptr getelementptr inbounds (<{ i64, [2 x i8] }>, ptr @.str.lit.8, i32 0, i32 1, i32 0))
  %1 = call ptr @_CG_f_120_2(ptr %0)
  %pr_beg = call ptr @_CG_wb_print_begin()
  call void @_CG_wb_emit_str_unquoted(ptr %1)
  %pr_end = call i64 @_CG_wb_print_end(ptr %pr_beg, i64 1)
  %fprim = call i64 @_CG_wb_unref(ptr %1)
  %2 = call ptr @_CG_f_119_1(ptr getelementptr inbounds (<{ i64, [4 x i8] }>, ptr @.str.lit.9, i32 0, i32 1, i32 0))
  %3 = call ptr @_CG_f_123_5(ptr %2)
  %4 = call i64 @_CG_f_121_3(ptr %3, ptr getelementptr inbounds (<{ i64, [4 x i8] }>, ptr @.str.lit.10, i32 0, i32 1, i32 0))
  %5 = call i64 @_CG_f_121_3(ptr %3, ptr getelementptr inbounds (<{ i64, [4 x i8] }>, ptr @.str.lit.11, i32 0, i32 1, i32 0))
  %6 = call ptr @_CG_f_122_4(ptr %0)
  %7 = call i64 @_CG_f_124_7(ptr %6)
  %8 = call ptr @_CG_f_119_1(ptr getelementptr inbounds (<{ i64, [3 x i8] }>, ptr @.str.lit.12, i32 0, i32 1, i32 0))
  %9 = call i64 @_CG_f_317_13(ptr %0)
  %10 = call ptr @_CG_f_119_1(ptr getelementptr inbounds (<{ i64, [4 x i8] }>, ptr @.str.lit.13, i32 0, i32 1, i32 0))
  %11 = call ptr @_CG_f_120_2(ptr %10)
  %12 = call i64 @_CG_f_331_14(ptr %10)
  %fprim1 = call i64 @_CG_wb_unref(ptr %11)
  %13 = call ptr @_CG_f_119_1(ptr getelementptr inbounds (<{ i64, [2 x i8] }>, ptr @.str.lit.14, i32 0, i32 1, i32 0))
  %14 = call ptr @_CG_f_119_1(ptr getelementptr inbounds (<{ i64, [2 x i8] }>, ptr @.str.lit.15, i32 0, i32 1, i32 0))
  %g = load ptr, ptr @g.__nullary_Nil, align 8
  %new = call ptr @_CG_wb_alloc(i64 24, i64 3)
  %15 = getelementptr inbounds nuw %"List::Cons.111", ptr %new, i32 0, i32 0
  store ptr @"_CG_type_List::Cons_111", ptr %15, align 8
  %16 = getelementptr inbounds nuw %"List::Cons.111", ptr %new, i32 0, i32 1
  store ptr %14, ptr %16, align 8
  %17 = getelementptr inbounds nuw %"List::Cons.111", ptr %new, i32 0, i32 2
  store ptr %g, ptr %17, align 8
  %new2 = call ptr @_CG_wb_alloc(i64 24, i64 3)
  %18 = getelementptr inbounds nuw %"List::Cons.111", ptr %new2, i32 0, i32 0
  store ptr @"_CG_type_List::Cons_111", ptr %18, align 8
  %19 = getelementptr inbounds nuw %"List::Cons.111", ptr %new2, i32 0, i32 1
  store ptr %13, ptr %19, align 8
  %20 = getelementptr inbounds nuw %"List::Cons.111", ptr %new2, i32 0, i32 2
  store ptr %new, ptr %20, align 8
  %21 = call ptr @_CG_f_125_8(ptr %new2)
  %pr_beg3 = call ptr @_CG_wb_print_begin()
  call void @_CG_wb_emit_str_unquoted(ptr %21)
  %pr_end4 = call i64 @_CG_wb_print_end(ptr %pr_beg3, i64 1)
  %fprim5 = call i64 @_CG_wb_unref(ptr %21)
  %22 = call ptr @_CG_f_119_1(ptr getelementptr inbounds (<{ i64, [2 x i8] }>, ptr @.str.lit.16, i32 0, i32 1, i32 0))
  %23 = call ptr @_CG_f_119_1(ptr getelementptr inbounds (<{ i64, [2 x i8] }>, ptr @.str.lit.17, i32 0, i32 1, i32 0))
  %g6 = load ptr, ptr @g.__nullary_Nil, align 8
  %new7 = call ptr @_CG_wb_alloc(i64 24, i64 3)
  %24 = getelementptr inbounds nuw %"List::Cons.111", ptr %new7, i32 0, i32 0
  store ptr @"_CG_type_List::Cons_111", ptr %24, align 8
  %25 = getelementptr inbounds nuw %"List::Cons.111", ptr %new7, i32 0, i32 1
  store ptr %23, ptr %25, align 8
  %26 = getelementptr inbounds nuw %"List::Cons.111", ptr %new7, i32 0, i32 2
  store ptr %g6, ptr %26, align 8
  %new8 = call ptr @_CG_wb_alloc(i64 24, i64 3)
  %27 = getelementptr inbounds nuw %"List::Cons.111", ptr %new8, i32 0, i32 0
  store ptr @"_CG_type_List::Cons_111", ptr %27, align 8
  %28 = getelementptr inbounds nuw %"List::Cons.111", ptr %new8, i32 0, i32 1
  store ptr %22, ptr %28, align 8
  %29 = getelementptr inbounds nuw %"List::Cons.111", ptr %new8, i32 0, i32 2
  store ptr %new7, ptr %29, align 8
  %30 = call ptr @_CG_f_127_12(ptr %new8)
  %31 = getelementptr inbounds nuw %"File::File.101", ptr %30, i32 0, i32 1
  %32 = load ptr, ptr %31, align 8
  %strcall = call ptr @_CG_wb_str_concat(ptr getelementptr inbounds (<{ i64, [6 x i8] }>, ptr @.str.lit.18, i32 0, i32 1, i32 0), ptr %32)
  %pr_beg9 = call ptr @_CG_wb_print_begin()
  call void @_CG_wb_emit_str_unquoted(ptr %strcall)
  %pr_end10 = call i64 @_CG_wb_print_end(ptr %pr_beg9, i64 1)
  %fprim11 = call i64 @_CG_wb_unref(ptr %strcall)
  %33 = call ptr @_CG_f_119_1(ptr getelementptr inbounds (<{ i64, [12 x i8] }>, ptr @.str.lit.19, i32 0, i32 1, i32 0))
  %34 = call i64 @_CG_f_385_15(ptr %33)
  %35 = call ptr @_CG_f_119_1(ptr getelementptr inbounds (<{ i64, [7 x i8] }>, ptr @.str.lit.20, i32 0, i32 1, i32 0))
  %new12 = call ptr @_CG_wb_alloc(i64 16, i64 3)
  %36 = getelementptr inbounds nuw %"Box::Box.115", ptr %new12, i32 0, i32 0
  store ptr @"_CG_type_Box::Box_115", ptr %36, align 8
  %37 = getelementptr inbounds nuw %"Box::Box.115", ptr %new12, i32 0, i32 1
  store ptr %35, ptr %37, align 8
  %38 = call ptr @_CG_f_119_1(ptr getelementptr inbounds (<{ i64, [6 x i8] }>, ptr @.str.lit.22, i32 0, i32 1, i32 0))
  %39 = getelementptr inbounds nuw %"Box::Box.115", ptr %new12, i32 0, i32 1
  %40 = load ptr, ptr %39, align 8
  %41 = call i64 @_CG_f_404_16(ptr %40)
  %42 = getelementptr inbounds nuw %"Box::Box.115", ptr %new12, i32 0, i32 1
  store ptr %38, ptr %42, align 8
  %43 = call ptr @_CG_f_119_1(ptr getelementptr inbounds (<{ i64, [9 x i8] }>, ptr @.str.lit.23, i32 0, i32 1, i32 0))
  %closure = call ptr @_CG_wb_alloc(i64 16, i64 4)
  %44 = getelementptr inbounds nuw %closure.633, ptr %closure, i32 0, i32 0
  store ptr @_CG_f_418_17, ptr %44, align 8
  %45 = getelementptr inbounds nuw %closure.633, ptr %closure, i32 0, i32 1
  store ptr %43, ptr %45, align 8
  %46 = call i64 @_CG_f_126_9(ptr %closure)
  %47 = call ptr @_CG_f_119_1(ptr getelementptr inbounds (<{ i64, [5 x i8] }>, ptr @.str.lit.24, i32 0, i32 1, i32 0))
  %pr_beg13 = call ptr @_CG_wb_print_begin()
  call void @_CG_wb_emit_str_unquoted(ptr getelementptr inbounds (<{ i64, [12 x i8] }>, ptr @.str.lit.25, i32 0, i32 1, i32 0))
  %pr_end14 = call i64 @_CG_wb_print_end(ptr %pr_beg13, i64 1)
  %48 = call i64 @_CG_f_441_18(ptr %47)
  %49 = call i64 @_CG_f_451_20(ptr %new12)
  %50 = call i64 @_CG_f_471_21(ptr %30)
  %51 = call i64 @_CG_f_481_24(ptr %new2)
  %52 = call i64 @_CG_f_533_26(ptr %3)
  %53 = call i64 @_CG_f_553_27(ptr %8)
  ret i64 0
}

define noundef ptr @_CG_f_78_29() {
main_prelude:
  %proto = call ptr @_CG_wb_alloc(i64 24, i64 5)
  store ptr %proto, ptr @"g.List::Cons", align 8
  %proto1 = call ptr @_CG_wb_alloc(i64 16, i64 5)
  store ptr %proto1, ptr @"g.File::File", align 8
  %proto2 = call ptr @_CG_wb_alloc(i64 16, i64 5)
  store ptr %proto2, ptr @g.__nullary_Nil, align 8
  %proto3 = call ptr @_CG_wb_alloc(i64 16, i64 5)
  store ptr %proto3, ptr @"g.List::Nil", align 8
  %proto4 = call ptr @_CG_wb_alloc(i64 24, i64 5)
  store ptr %proto4, ptr @"g.Log::Log", align 8
  %proto5 = call ptr @_CG_wb_alloc(i64 16, i64 5)
  store ptr %proto5, ptr @"g.Box::Box", align 8
  br label %entry

entry:                                            ; preds = %main_prelude
  %new = call ptr @_CG_wb_alloc(i64 16, i64 5)
  %0 = getelementptr inbounds nuw %"List::Nil.108", ptr %new, i32 0, i32 0
  store ptr @"_CG_type_List::Nil_108", ptr %0, align 8
  store ptr %new, ptr @g.__nullary_Nil, align 8
  %1 = call i64 @_CG_f_292_28()
  call void @_CG_wb_emit_dirty_marker()
  call void @_CG_wb_emit_i64(i64 0)
  call void @_CG_wb_emit_raw(ptr getelementptr inbounds (<{ i64, [2 x i8] }>, ptr @.str.lit.26, i32 0, i32 1, i32 0))
  ret ptr null
}

declare ptr @_CG_wb_str_concat(ptr, ptr)

declare ptr @_CG_wb_print_begin()

declare void @_CG_wb_emit_str_unquoted(ptr)

declare i64 @_CG_wb_print_end(ptr, i64)

declare i64 @_CG_wb_unref(ptr)

declare i64 @_CG_wb_retain(ptr)

declare ptr @_CG_wb_alloc(i64, i64)

declare i64 @_CG_wb_free(ptr)

declare void @_CG_wb_emit_dirty_marker()

declare void @_CG_wb_emit_i64(i64)

declare void @_CG_wb_emit_raw(ptr)

define i32 @main(i32 %argc, ptr %argv) {
entry:
  call void @_CG_gc_init()
  %0 = sext i32 %argc to i64
  call void @_CG_set_argv(i64 %0, ptr %argv)
  %1 = call ptr @_CG_f_78_29()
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
