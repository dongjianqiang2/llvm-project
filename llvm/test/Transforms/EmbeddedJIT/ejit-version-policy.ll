; RUN: split-file %s %t
; RUN: %python -c "open(r'%t/listed.cfg', 'wb').write(b'  # exact linkage names\r\n\r\n local.entry\x241 \t\r\n_Z3foov\r\n_Z3foov\r\nother_tu_entry\r\nhelper\r\n')"
; RUN: opt -passes=ejit-register-bitcode -enable-ejit-global-ctors=true -ejit-multi-version-funcs=%t/listed.cfg -S %t/input.ll | FileCheck %s --check-prefixes=MIXED,CTOR
; RUN: opt -passes=ejit-register-bitcode -enable-ejit-global-ctors=false -ejit-multi-version-funcs=%t/listed.cfg -S %t/input.ll | FileCheck %s --check-prefix=MIXED --implicit-check-not=llvm.global_ctors
; RUN: opt -passes=ejit-register-bitcode -ejit-multi-version-funcs=%t/empty.cfg -S %t/input.ll | FileCheck %s --check-prefix=EMPTY
; RUN: opt -passes=ejit-register-bitcode -ejit-multi-version-funcs=%t/comments.cfg -S %t/input.ll | FileCheck %s --check-prefix=EMPTY
; RUN: opt -passes=ejit-register-bitcode -enable-ejit-global-ctors=true -S %t/input.ll | FileCheck %s --check-prefixes=DEFAULT,CTOR --implicit-check-not=ejit_register_version_policy --implicit-check-not='i32 8,'
; RUN: opt -passes=ejit-register-bitcode -enable-ejit-global-ctors=false -S %t/input.ll | FileCheck %s --check-prefix=DEFAULT --implicit-check-not=ejit_register_version_policy --implicit-check-not='i32 8,' --implicit-check-not=llvm.global_ctors
;
; Both registration transports use the original entry name, including local
; entries. A listed helper is not an entry, duplicates produce no extra records,
; and names belonging to another TU need not be present here.
;
; CTOR: @llvm.global_ctors = appending global
; MIXED-DAG: [[LOCAL:@\.ejit\.str\.[.0-9]*]] = private constant {{.*}} c"local.entry$1\00"
; MIXED-DAG: [[SEL:@\.ejit\.str\.[.0-9]*]] = private constant {{.*}} c"foo\00"
; MIXED-DAG: [[MANGLED:@\.ejit\.str\.[.0-9]*]] = private constant {{.*}} c"_Z3foov\00"
; MIXED: @.ejit.registry.bitcode = private constant [9 x
; MIXED-SAME: i32 8, ptr [[LOCAL]], ptr null, ptr null, i64 1
; MIXED-SAME: i32 8, ptr [[SEL]], ptr null, ptr null, i64 2
; MIXED-SAME: i32 8, ptr [[MANGLED]], ptr null, ptr null, i64 1
; MIXED-SAME: section ".ejit_bitcode"
; MIXED-LABEL: define internal void @ejit_auto_register()
; MIXED: call void @ejit_register_bitcode(ptr [[CN1:@[^, ]+]],
; MIXED-NEXT: call void @ejit_register_version_policy(ptr [[CN1]], i32 1)
; MIXED-NEXT: call void @ejit_register_bitcode(ptr [[CN2:@[^, ]+]],
; MIXED-NEXT: call void @ejit_register_version_policy(ptr [[CN2]], i32 2)
; MIXED-NEXT: call void @ejit_register_bitcode(ptr [[CN3:@[^, ]+]],
; MIXED-NEXT: call void @ejit_register_version_policy(ptr [[CN3]], i32 1)
; MIXED-NOT: call void @ejit_register_version_policy
; MIXED: ret void
; MIXED: declare void @ejit_register_version_policy(ptr, i32)
;
; EMPTY: @.ejit.registry.bitcode = private constant [9 x
; EMPTY-SAME: i32 8, ptr {{[^,]+}}, ptr null, ptr null, i64 2
; EMPTY-SAME: i32 8, ptr {{[^,]+}}, ptr null, ptr null, i64 2
; EMPTY-SAME: i32 8, ptr {{[^,]+}}, ptr null, ptr null, i64 2
; EMPTY-SAME: section ".ejit_bitcode"
; EMPTY-LABEL: define internal void @ejit_auto_register()
; EMPTY-COUNT-3: call void @ejit_register_version_policy(ptr {{[^,]+}}, i32 2)
; EMPTY-NOT: call void @ejit_register_version_policy
; EMPTY: ret void
;
; DEFAULT: @.ejit.registry.bitcode = private constant [6 x
; DEFAULT-SAME: section ".ejit_bitcode"
; DEFAULT-LABEL: define internal void @ejit_auto_register()
; DEFAULT-COUNT-3: call void @ejit_register_bitcode(
; DEFAULT: ret void
;
;--- input.ll
define internal void @local.entry$1() !ejit.metadata !0 {
  ret void
}
define void @foo() !ejit.metadata !0 {
  ret void
}
define void @_Z3foov() !ejit.metadata !0 {
  ret void
}
define void @helper() {
  ret void
}
!0 = !{!{!"ejit_entry"}}
;
;--- empty.cfg
;--- comments.cfg
  # No listed entries.

# Every entry preserves runtime dimensions.
