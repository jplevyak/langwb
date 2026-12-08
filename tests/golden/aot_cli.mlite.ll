; ModuleID = 'ifa_output'
source_filename = "<langwb-aot>"

%_CG_TypeObject = type { i32, ptr, ptr }
%"MList::MCons.82" = type { ptr, i64, ptr }
%"MList::MNil.79" = type { ptr, i64 }

@g.__nullary_MNil = internal global ptr null
@"g.MList::MNil" = internal global ptr null
@"g.MList::MCons" = internal global ptr null
@"_CG_class_MList::MNil_79" = internal global %_CG_TypeObject { i32 0, ptr getelementptr inbounds (<{ i64, [12 x i8] }>, ptr @.str.lit, i32 0, i32 1, i32 0), ptr @"_CG_class_MList::MNil_79" }
@.str.lit = private constant <{ i64, [12 x i8] }> <{ i64 11, [12 x i8] c"MList::MNil\00" }>
@"_CG_type_MList::MNil_79" = internal global %_CG_TypeObject { i32 0, ptr getelementptr inbounds (<{ i64, [12 x i8] }>, ptr @.str.lit, i32 0, i32 1, i32 0), ptr @"_CG_class_MList::MNil_79" }
@"_CG_class_MList::MCons_82" = internal global %_CG_TypeObject { i32 0, ptr getelementptr inbounds (<{ i64, [13 x i8] }>, ptr @.str.lit.1, i32 0, i32 1, i32 0), ptr @"_CG_class_MList::MCons_82" }
@.str.lit.1 = private constant <{ i64, [13 x i8] }> <{ i64 12, [13 x i8] c"MList::MCons\00" }>
@"_CG_type_MList::MCons_82" = internal global %_CG_TypeObject { i32 0, ptr getelementptr inbounds (<{ i64, [13 x i8] }>, ptr @.str.lit.1, i32 0, i32 1, i32 0), ptr @"_CG_class_MList::MCons_82" }
@.str.lit.2 = private constant <{ i64, [19 x i8] }> <{ i64 18, [19 x i8] c"assertion failed: \00" }>
@.str.lit.3 = private constant <{ i64, [21 x i8] }> <{ i64 20, [21 x i8] c"clock went backwards\00" }>
@.str.lit.4 = private constant <{ i64, [3 x i8] }> <{ i64 2, [3 x i8] c": \00" }>
@.str.lit.5 = private constant <{ i64, [14 x i8] }> <{ i64 13, [14 x i8] c"mlite_version\00" }>
@.str.lit.6 = private constant <{ i64, [11 x i8] }> <{ i64 10, [11 x i8] c"abs_i(-42)\00" }>
@.str.lit.7 = private constant <{ i64, [7 x i8] }> <{ i64 6, [7 x i8] c"spread\00" }>
@.str.lit.8 = private constant <{ i64, [10 x i8] }> <{ i64 9, [10 x i8] c"spread_sq\00" }>
@.str.lit.9 = private constant <{ i64, [6 x i8] }> <{ i64 5, [6 x i8] c"cubes\00" }>
@div.zero.msg = private unnamed_addr constant [66 x i8] c"examples/mlite/aot_cli.mlite:24: error: integer division by zero\0A\00", align 1
@.str.lit.10 = private constant <{ i64, [5 x i8] }> <{ i64 4, [5 x i8] c"busy\00" }>
@.str.lit.11 = private constant <{ i64, [22 x i8] }> <{ i64 21, [22 x i8] c"elapsed: non-negative\00" }>
@.str.lit.12 = private constant <{ i64, [2 x i8] }> <{ i64 1, [2 x i8] c"\0A\00" }>
@.str.lit.13 = private constant <{ i64, [18 x i8] }> <{ i64 17, [18 x i8] c"elapsed: negative\00" }>

define noundef i64 @_CG_f_86_0(ptr noundef %0, i64 noundef %1) {
entry:
  %2 = alloca i64, align 8
  store i64 0, ptr %2, align 4
  %3 = alloca ptr, align 8
  store ptr null, ptr %3, align 8
  %4 = alloca i64, align 8
  store i64 0, ptr %4, align 4
  %5 = alloca i64, align 8
  store i64 0, ptr %5, align 4
  store i64 %1, ptr %2, align 4
  store ptr %0, ptr %3, align 8
  %6 = load ptr, ptr %3, align 8
  %7 = load ptr, ptr %3, align 8
  %classtag = load ptr, ptr %7, align 8
  %isocmp = icmp eq ptr %classtag, @"_CG_type_MList::MNil_79"
  %8 = or i1 false, %isocmp
  br i1 %8, label %t_edge, label %f_edge

L3:                                               ; preds = %t_edge
  %9 = load i64, ptr %2, align 4
  store i64 %9, ptr %5, align 4
  %10 = load i64, ptr %5, align 4
  store i64 %10, ptr %5, align 4
  br label %L5

L4:                                               ; preds = %f_edge
  %11 = load i64, ptr %2, align 4
  store i64 %11, ptr %2, align 4
  %12 = load ptr, ptr %3, align 8
  store ptr %12, ptr %3, align 8
  br label %L0

L0:                                               ; preds = %L4
  %13 = load ptr, ptr %3, align 8
  %14 = getelementptr inbounds nuw %"MList::MCons.82", ptr %13, i32 0, i32 2
  %15 = load ptr, ptr %14, align 8
  %16 = load ptr, ptr %3, align 8
  %17 = getelementptr inbounds nuw %"MList::MCons.82", ptr %16, i32 0, i32 1
  %18 = load i64, ptr %17, align 4
  %19 = load i64, ptr %2, align 4
  %20 = call i64 @_CG_f_270_7(i64 %19, i64 %18)
  %21 = call i64 @_CG_f_86_0(ptr %15, i64 %20)
  store i64 %21, ptr %4, align 4
  %22 = load i64, ptr %4, align 4
  store i64 %22, ptr %4, align 4
  br label %L2

L2:                                               ; preds = %L0
  %23 = load i64, ptr %4, align 4
  store i64 %23, ptr %5, align 4
  %24 = load i64, ptr %5, align 4
  store i64 %24, ptr %5, align 4
  br label %L5

L5:                                               ; preds = %L2, %L3
  %25 = load i64, ptr %5, align 4
  ret i64 %25

t_edge:                                           ; preds = %entry
  %26 = load i64, ptr %2, align 4
  store i64 %26, ptr %2, align 4
  br label %L3

f_edge:                                           ; preds = %entry
  %27 = load i64, ptr %2, align 4
  store i64 %27, ptr %2, align 4
  %28 = load ptr, ptr %3, align 8
  store ptr %28, ptr %3, align 8
  br label %L4
}

define noundef ptr @_CG_f_91_1(i64 noundef %0, i64 noundef %1, ptr noundef %2) {
entry:
  %3 = alloca ptr, align 8
  store ptr null, ptr %3, align 8
  %4 = alloca i64, align 8
  store i64 0, ptr %4, align 4
  %5 = alloca i64, align 8
  store i64 0, ptr %5, align 4
  %6 = alloca ptr, align 8
  store ptr null, ptr %6, align 8
  store i64 %1, ptr %5, align 4
  store ptr %2, ptr %3, align 8
  %7 = load i64, ptr %5, align 4
  %8 = icmp slt i64 %7, 0
  br i1 %8, label %t_edge, label %f_edge

L9:                                               ; preds = %t_edge
  %9 = load ptr, ptr %3, align 8
  store ptr %9, ptr %6, align 8
  %10 = load ptr, ptr %6, align 8
  store ptr %10, ptr %6, align 8
  br label %L11

L10:                                              ; preds = %f_edge
  %11 = load i64, ptr %5, align 4
  %12 = sub nsw i64 %11, 1
  %new = call ptr @_CG_wb_alloc(i64 24, i64 3)
  %13 = getelementptr inbounds nuw %"MList::MCons.82", ptr %new, i32 0, i32 0
  store ptr @"_CG_type_MList::MCons_82", ptr %13, align 8
  %14 = load i64, ptr %5, align 4
  %15 = getelementptr inbounds nuw %"MList::MCons.82", ptr %new, i32 0, i32 1
  store i64 %14, ptr %15, align 4
  %16 = load ptr, ptr %3, align 8
  %17 = getelementptr inbounds nuw %"MList::MCons.82", ptr %new, i32 0, i32 2
  store ptr %16, ptr %17, align 8
  %18 = call ptr @_CG_f_91_1(i64 0, i64 %12, ptr %new)
  store ptr %18, ptr %6, align 8
  %19 = load ptr, ptr %6, align 8
  store ptr %19, ptr %6, align 8
  br label %L11

L11:                                              ; preds = %L10, %L9
  %20 = load ptr, ptr %6, align 8
  ret ptr %20

t_edge:                                           ; preds = %entry
  %21 = load ptr, ptr %3, align 8
  store ptr %21, ptr %3, align 8
  br label %L9

f_edge:                                           ; preds = %entry
  %22 = load ptr, ptr %3, align 8
  store ptr %22, ptr %3, align 8
  store i64 0, ptr %4, align 4
  %23 = load i64, ptr %5, align 4
  store i64 %23, ptr %5, align 4
  br label %L10
}

define noundef ptr @_CG_f_92_2(i64 noundef %0, i64 noundef %1) {
entry:
  %g = load ptr, ptr @g.__nullary_MNil, align 8
  %2 = call ptr @_CG_f_91_11(i64 0, i64 99, ptr %g)
  ret ptr %2
}

define noundef i1 @_CG_f_99_3(i1 noundef %0) {
entry:
  br i1 %0, label %t_edge, label %f_edge

L12:                                              ; preds = %t_edge
  br label %L14

L13:                                              ; preds = %f_edge
  %strcall = call ptr @_CG_wb_str_concat(ptr getelementptr inbounds (<{ i64, [19 x i8] }>, ptr @.str.lit.2, i32 0, i32 1, i32 0), ptr getelementptr inbounds (<{ i64, [21 x i8] }>, ptr @.str.lit.3, i32 0, i32 1, i32 0))
  %pr_beg = call ptr @_CG_wb_print_begin()
  call void @_CG_wb_emit_str_unquoted(ptr %strcall)
  %pr_end = call i64 @_CG_wb_print_end(ptr %pr_beg, i64 1)
  call void @exit(i64 1)
  br label %L14

L14:                                              ; preds = %L13, %L12
  ret i1 false

t_edge:                                           ; preds = %entry
  br label %L12

f_edge:                                           ; preds = %entry
  br label %L13
}

define noundef i64 @_CG_f_227_4(ptr noundef %0, i64 noundef %1) {
entry:
  %strcall = call ptr @_CG_wb_str_concat(ptr %0, ptr getelementptr inbounds (<{ i64, [3 x i8] }>, ptr @.str.lit.4, i32 0, i32 1, i32 0))
  %strcall1 = call ptr @_CG_wb_int_to_str(i64 %1)
  %strcall2 = call ptr @_CG_wb_str_concat(ptr %strcall, ptr %strcall1)
  %pr_beg = call ptr @_CG_wb_print_begin()
  call void @_CG_wb_emit_str_unquoted(ptr %strcall2)
  %pr_end = call i64 @_CG_wb_print_end(ptr %pr_beg, i64 1)
  ret i64 0
}

define noundef i64 @_CG_f_254_5(i64 noundef %0, i64 noundef %1) {
entry:
  %2 = sub nsw i64 %1, 50
  %fprim = call i64 @llabs(i64 %2)
  %3 = add nsw i64 %0, %fprim
  ret i64 %3
}

define noundef i64 @_CG_f_228_6(ptr noundef %0) {
entry:
  %1 = call i64 @_CG_f_86_10(ptr %0, i64 0)
  ret i64 %1
}

define noundef i64 @_CG_f_270_7(i64 noundef %0, i64 noundef %1) {
entry:
  %2 = sub nsw i64 %1, 50
  %fprim = call i64 @llabs(i64 %2)
  %3 = mul nsw i64 %fprim, %fprim
  %4 = add nsw i64 %0, %3
  ret i64 %4
}

define noundef i64 @_CG_f_229_8(ptr noundef %0) {
entry:
  %1 = call i64 @_CG_f_86_0(ptr %0, i64 0)
  ret i64 %1
}

define noundef ptr @_CG_f_78_9() {
main_prelude:
  %proto = call ptr @_CG_wb_alloc(i64 16, i64 5)
  store ptr %proto, ptr @"g.MList::MNil", align 8
  %proto4 = call ptr @_CG_wb_alloc(i64 16, i64 5)
  store ptr %proto4, ptr @g.__nullary_MNil, align 8
  %proto5 = call ptr @_CG_wb_alloc(i64 24, i64 5)
  store ptr %proto5, ptr @"g.MList::MCons", align 8
  br label %entry

entry:                                            ; preds = %main_prelude
  %0 = alloca i64, align 8
  store i64 0, ptr %0, align 4
  %1 = alloca i64, align 8
  store i64 0, ptr %1, align 4
  %2 = alloca i64, align 8
  store i64 0, ptr %2, align 4
  %3 = alloca i64, align 8
  store i64 0, ptr %3, align 4
  %4 = alloca ptr, align 8
  store ptr null, ptr %4, align 8
  %new = call ptr @_CG_wb_alloc(i64 16, i64 5)
  %5 = getelementptr inbounds nuw %"MList::MNil.79", ptr %new, i32 0, i32 0
  store ptr @"_CG_type_MList::MNil_79", ptr %5, align 8
  store ptr %new, ptr @g.__nullary_MNil, align 8
  %fprim = call i64 @clock()
  %6 = call ptr @_CG_f_92_2(i64 0, i64 100)
  %fprim1 = call i64 @clock()
  %7 = sub nsw i64 %fprim1, %fprim
  %8 = call i64 @_CG_f_227_4(ptr getelementptr inbounds (<{ i64, [14 x i8] }>, ptr @.str.lit.5, i32 0, i32 1, i32 0), i64 4)
  %9 = call i64 @_CG_f_227_4(ptr getelementptr inbounds (<{ i64, [11 x i8] }>, ptr @.str.lit.6, i32 0, i32 1, i32 0), i64 42)
  %10 = call i64 @_CG_f_228_6(ptr %6)
  %11 = call i64 @_CG_f_227_4(ptr getelementptr inbounds (<{ i64, [7 x i8] }>, ptr @.str.lit.7, i32 0, i32 1, i32 0), i64 %10)
  %12 = call i64 @_CG_f_229_8(ptr %6)
  %13 = call i64 @_CG_f_227_4(ptr getelementptr inbounds (<{ i64, [10 x i8] }>, ptr @.str.lit.8, i32 0, i32 1, i32 0), i64 %12)
  %14 = call i64 @_CG_f_227_4(ptr getelementptr inbounds (<{ i64, [6 x i8] }>, ptr @.str.lit.9, i32 0, i32 1, i32 0), i64 35)
  store i64 0, ptr %0, align 4
  store i64 1, ptr %1, align 4
  store i64 20000, ptr %2, align 4
  br label %L15

L15:                                              ; preds = %div.ok, %entry
  %15 = load i64, ptr %1, align 4
  %16 = icmp sle i64 %15, 20000
  br i1 %16, label %t_edge, label %f_edge

L17:                                              ; preds = %t_edge
  %17 = load i64, ptr %1, align 4
  br i1 false, label %div.by_zero, label %div.ok, !prof !5

L16:                                              ; preds = %f_edge
  %18 = load i64, ptr %0, align 4
  %19 = call i64 @_CG_f_227_4(ptr getelementptr inbounds (<{ i64, [5 x i8] }>, ptr @.str.lit.10, i32 0, i32 1, i32 0), i64 %18)
  %20 = icmp sge i64 %7, 0
  %21 = call i1 @_CG_f_99_3(i1 %20)
  %22 = icmp sge i64 %7, 0
  br i1 %22, label %t_edge2, label %f_edge3

L18:                                              ; preds = %t_edge2
  store ptr getelementptr inbounds (<{ i64, [22 x i8] }>, ptr @.str.lit.11, i32 0, i32 1, i32 0), ptr %4, align 8
  br label %L20

L19:                                              ; preds = %f_edge3
  store ptr getelementptr inbounds (<{ i64, [18 x i8] }>, ptr @.str.lit.13, i32 0, i32 1, i32 0), ptr %4, align 8
  br label %L20

L20:                                              ; preds = %L19, %L18
  %23 = load ptr, ptr %4, align 8
  %pr_beg = call ptr @_CG_wb_print_begin()
  call void @_CG_wb_emit_str_unquoted(ptr %23)
  %pr_end = call i64 @_CG_wb_print_end(ptr %pr_beg, i64 1)
  call void @_CG_wb_emit_dirty_marker()
  call void @_CG_wb_emit_i64(i64 0)
  call void @_CG_wb_emit_raw(ptr getelementptr inbounds (<{ i64, [2 x i8] }>, ptr @.str.lit.12, i32 0, i32 1, i32 0))
  ret ptr null

t_edge:                                           ; preds = %L15
  %24 = load i64, ptr %0, align 4
  store i64 %24, ptr %0, align 4
  %25 = load i64, ptr %1, align 4
  store i64 %25, ptr %1, align 4
  store i64 20000, ptr %3, align 4
  br label %L17

f_edge:                                           ; preds = %L15
  %26 = load i64, ptr %0, align 4
  store i64 %26, ptr %0, align 4
  br label %L16

div.by_zero:                                      ; preds = %L17
  call void @_CG_div_by_zero(ptr @div.zero.msg, i64 65)
  unreachable

div.ok:                                           ; preds = %L17
  %27 = srem i64 %17, 7
  %28 = select i1 false, i64 0, i64 %27
  %29 = icmp ne i64 %28, 0
  %30 = icmp slt i64 %28, 0
  %31 = xor i1 %30, false
  %32 = and i1 %29, %31
  %33 = add i64 %28, 7
  %34 = select i1 %32, i64 %33, i64 %28
  %35 = load i64, ptr %0, align 4
  %36 = add nsw i64 %35, %34
  store i64 %36, ptr %0, align 4
  %37 = load i64, ptr %1, align 4
  %38 = add nsw i64 %37, 1
  store i64 %38, ptr %1, align 4
  %39 = load i64, ptr %0, align 4
  store i64 %39, ptr %0, align 4
  %40 = load i64, ptr %1, align 4
  store i64 %40, ptr %1, align 4
  store i64 20000, ptr %2, align 4
  br label %L15

t_edge2:                                          ; preds = %L16
  br label %L18

f_edge3:                                          ; preds = %L16
  br label %L19
}

define noundef i64 @_CG_f_86_10(ptr noundef %0, i64 noundef %1) {
entry:
  %2 = alloca i64, align 8
  store i64 0, ptr %2, align 4
  %3 = alloca ptr, align 8
  store ptr null, ptr %3, align 8
  %4 = alloca i64, align 8
  store i64 0, ptr %4, align 4
  %5 = alloca i64, align 8
  store i64 0, ptr %5, align 4
  store i64 %1, ptr %2, align 4
  store ptr %0, ptr %3, align 8
  %6 = load ptr, ptr %3, align 8
  %7 = load ptr, ptr %3, align 8
  %classtag = load ptr, ptr %7, align 8
  %isocmp = icmp eq ptr %classtag, @"_CG_type_MList::MNil_79"
  %8 = or i1 false, %isocmp
  br i1 %8, label %t_edge, label %f_edge

L3:                                               ; preds = %t_edge
  %9 = load i64, ptr %2, align 4
  store i64 %9, ptr %5, align 4
  %10 = load i64, ptr %5, align 4
  store i64 %10, ptr %5, align 4
  br label %L5

L4:                                               ; preds = %f_edge
  %11 = load i64, ptr %2, align 4
  store i64 %11, ptr %2, align 4
  %12 = load ptr, ptr %3, align 8
  store ptr %12, ptr %3, align 8
  br label %L0

L0:                                               ; preds = %L4
  %13 = load ptr, ptr %3, align 8
  %14 = getelementptr inbounds nuw %"MList::MCons.82", ptr %13, i32 0, i32 2
  %15 = load ptr, ptr %14, align 8
  %16 = load ptr, ptr %3, align 8
  %17 = getelementptr inbounds nuw %"MList::MCons.82", ptr %16, i32 0, i32 1
  %18 = load i64, ptr %17, align 4
  %19 = load i64, ptr %2, align 4
  %20 = call i64 @_CG_f_254_5(i64 %19, i64 %18)
  %21 = call i64 @_CG_f_86_10(ptr %15, i64 %20)
  store i64 %21, ptr %4, align 4
  %22 = load i64, ptr %4, align 4
  store i64 %22, ptr %4, align 4
  br label %L2

L2:                                               ; preds = %L0
  %23 = load i64, ptr %4, align 4
  store i64 %23, ptr %5, align 4
  %24 = load i64, ptr %5, align 4
  store i64 %24, ptr %5, align 4
  br label %L5

L5:                                               ; preds = %L2, %L3
  %25 = load i64, ptr %5, align 4
  ret i64 %25

t_edge:                                           ; preds = %entry
  %26 = load i64, ptr %2, align 4
  store i64 %26, ptr %2, align 4
  br label %L3

f_edge:                                           ; preds = %entry
  %27 = load i64, ptr %2, align 4
  store i64 %27, ptr %2, align 4
  %28 = load ptr, ptr %3, align 8
  store ptr %28, ptr %3, align 8
  br label %L4
}

define noundef ptr @_CG_f_91_11(i64 noundef %0, i64 noundef %1, ptr noundef %2) {
entry:
  %3 = alloca ptr, align 8
  store ptr null, ptr %3, align 8
  %4 = alloca i64, align 8
  store i64 0, ptr %4, align 4
  %5 = alloca i64, align 8
  store i64 0, ptr %5, align 4
  %6 = alloca ptr, align 8
  store ptr null, ptr %6, align 8
  store ptr %2, ptr %3, align 8
  %7 = load ptr, ptr %3, align 8
  store ptr %7, ptr %3, align 8
  store i64 0, ptr %4, align 4
  store i64 99, ptr %5, align 4
  br label %L10

L10:                                              ; preds = %entry
  %new = call ptr @_CG_wb_alloc(i64 24, i64 3)
  %8 = getelementptr inbounds nuw %"MList::MCons.82", ptr %new, i32 0, i32 0
  store ptr @"_CG_type_MList::MCons_82", ptr %8, align 8
  %9 = getelementptr inbounds nuw %"MList::MCons.82", ptr %new, i32 0, i32 1
  store i64 99, ptr %9, align 4
  %10 = load ptr, ptr %3, align 8
  %11 = getelementptr inbounds nuw %"MList::MCons.82", ptr %new, i32 0, i32 2
  store ptr %10, ptr %11, align 8
  %12 = call ptr @_CG_f_91_1(i64 0, i64 98, ptr %new)
  store ptr %12, ptr %6, align 8
  %13 = load ptr, ptr %6, align 8
  store ptr %13, ptr %6, align 8
  br label %L11

L11:                                              ; preds = %L10
  %14 = load ptr, ptr %6, align 8
  ret ptr %14
}

declare ptr @_CG_wb_alloc(i64, i64)

declare ptr @_CG_wb_str_concat(ptr, ptr)

declare ptr @_CG_wb_print_begin()

declare void @_CG_wb_emit_str_unquoted(ptr)

declare i64 @_CG_wb_print_end(ptr, i64)

declare void @exit(i64)

declare ptr @_CG_wb_int_to_str(i64)

declare i64 @llabs(i64)

declare i64 @clock()

; Function Attrs: cold noinline noreturn
define private void @_CG_div_by_zero(ptr %0, i64 %1) #0 {
entry:
  %2 = call i64 @write(i32 2, ptr %0, i64 %1)
  call void @exit(i64 1)
  unreachable
}

declare i64 @write(i32, ptr, i64)

declare void @_CG_wb_emit_dirty_marker()

declare void @_CG_wb_emit_i64(i64)

declare void @_CG_wb_emit_raw(ptr)

define i32 @main(i32 %argc, ptr %argv) {
entry:
  call void @_CG_gc_init()
  %0 = sext i32 %argc to i64
  call void @_CG_set_argv(i64 %0, ptr %argv)
  %1 = call ptr @_CG_f_78_9()
  call void @_CG_event_loop_run(ptr null)
  ret i32 0
}

declare void @_CG_gc_init()

declare void @_CG_set_argv(i64, ptr)

declare void @_CG_event_loop_run(ptr)

attributes #0 = { cold noinline noreturn }

!llvm.module.flags = !{!0, !1, !2}
!llvm.dbg.cu = !{!3}

!0 = !{i32 8, !"PIC Level", i32 2}
!1 = !{i32 7, !"PIE Level", i32 0}
!2 = !{i32 2, !"Debug Info Version", i32 3}
!3 = distinct !DICompileUnit(language: DW_LANG_C, file: !4, producer: "ifa-compiler", isOptimized: false, runtimeVersion: 0, emissionKind: FullDebug)
!4 = !DIFile(filename: "<langwb-aot>", directory: ".")
!5 = !{!"branch_weights", i32 1, i32 1000000}
