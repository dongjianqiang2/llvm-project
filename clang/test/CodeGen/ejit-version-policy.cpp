// RUN: echo _Z3foov > %t.cfg
// RUN: %clang -target x86_64-unknown-linux-gnu -O0 -S -emit-llvm -mllvm -ejit-multi-version-funcs=%t.cfg %s -o - | FileCheck %s --check-prefix=MIXED
// RUN: %clang -target x86_64-unknown-linux-gnu -O0 -S -emit-llvm -mllvm -enable-ejit-global-ctors=false -mllvm -ejit-multi-version-funcs=%t.cfg %s -o - | FileCheck %s --check-prefix=MIXED --implicit-check-not=llvm.global_ctors
// RUN: echo foo > %t.source-name.cfg
// RUN: %clang -target x86_64-unknown-linux-gnu -O0 -S -emit-llvm -mllvm -ejit-multi-version-funcs=%t.source-name.cfg %s -o - | FileCheck %s --check-prefix=SEL
// RUN: %python -c "open(r'%t.empty.cfg', 'w').close()"
// RUN: %clang -target x86_64-unknown-linux-gnu -O0 -S -emit-llvm -mllvm -ejit-multi-version-funcs=%t.empty.cfg %s -o - | FileCheck %s --check-prefix=SEL
// RUN: %clang -target x86_64-unknown-linux-gnu -O0 -S -emit-llvm %s -o - | FileCheck %s --check-prefix=DEFAULT --implicit-check-not=ejit_register_version_policy --implicit-check-not='i32 8, ptr'
// RUN: not %clang -target x86_64-unknown-linux-gnu -O0 -S -emit-llvm -DEMPTY_TU -mllvm -ejit-multi-version-funcs=%t.missing.cfg %s -o - 2>&1 | FileCheck %s --check-prefix=READ
// RUN: not %clang -target x86_64-unknown-linux-gnu -O0 -S -emit-llvm -DEMPTY_TU -mllvm -ejit-multi-version-funcs= %s -o - 2>&1 | FileCheck %s --check-prefix=FILENAME
// RUN: %clang -target x86_64-unknown-linux-gnu -O0 -S -emit-llvm -DEMPTY_TU -mllvm -ejit-multi-version-funcs=%t.cfg %s -o - | FileCheck %s --check-prefix=NOENTRY --implicit-check-not=ejit_register_version_policy

// Exercise the public driver spelling, not just direct opt/cc1 invocation.
// C++ source names do not match linkage names, and other-TU names are valid.
#ifndef EMPTY_TU
__attribute__((ejit_entry)) int foo() { return 1; }
__attribute__((ejit_entry)) int bar() { return 2; }
#else
int ordinary() { return 0; }
#endif

// MIXED: @.ejit.registry.bitcode = private constant
// MIXED-SAME: i32 8, ptr {{[^,]+}}, ptr null, ptr null, i64 1
// MIXED-SAME: i32 8, ptr {{[^,]+}}, ptr null, ptr null, i64 2
// MIXED-SAME: section ".ejit_bitcode"
// MIXED-LABEL: define internal void @ejit_auto_register()
// MIXED: call void @ejit_register_version_policy(ptr {{[^,]+}}, i32 1)
// MIXED: call void @ejit_register_version_policy(ptr {{[^,]+}}, i32 2)
// MIXED-NOT: call void @ejit_register_version_policy
// MIXED: ret void
// SEL: @.ejit.registry.bitcode = private constant
// SEL-SAME: i32 8, ptr {{[^,]+}}, ptr null, ptr null, i64 2
// SEL-SAME: i32 8, ptr {{[^,]+}}, ptr null, ptr null, i64 2
// SEL-LABEL: define internal void @ejit_auto_register()
// SEL-COUNT-2: call void @ejit_register_version_policy(ptr {{[^,]+}}, i32 2)
// SEL-NOT: call void @ejit_register_version_policy
// SEL: ret void
// DEFAULT: @.ejit.registry.bitcode = private constant
// READ: -ejit-multi-version-funcs: cannot read '{{.*}}missing.cfg':
// FILENAME: -ejit-multi-version-funcs: filename must not be empty
// NOENTRY: define {{.*}} @_Z8ordinaryv()
