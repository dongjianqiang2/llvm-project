; RUN: split-file %s %t
; RUN: not opt -passes=ejit-register-bitcode -ejit-multi-version-funcs= -disable-output %t/no-entry.ll 2>&1 | FileCheck %s --check-prefix=NO-FILENAME
; RUN: not opt -passes=ejit-register-bitcode -ejit-multi-version-funcs=%t/missing.cfg -disable-output %t/no-entry.ll 2>&1 | FileCheck %s --check-prefix=READ
; RUN: not opt -passes=ejit-register-bitcode -ejit-multi-version-funcs=%t/bad.cfg -disable-output %t/no-entry.ll 2>&1 | FileCheck %s --check-prefix=BAD
; RUN: not opt -passes=ejit-register-bitcode -ejit-multi-version-funcs=%t/operand.cfg -disable-output %t/no-entry.ll 2>&1 | FileCheck %s --check-prefix=OPERAND
; RUN: not opt -passes=ejit-register-bitcode -ejit-multi-version-funcs=%t/signature.cfg -disable-output %t/no-entry.ll 2>&1 | FileCheck %s --check-prefix=SIGNATURE
; RUN: not opt -passes=ejit-register-bitcode -ejit-multi-version-funcs=%t/inline-comment.cfg -disable-output %t/no-entry.ll 2>&1 | FileCheck %s --check-prefix=INLINE
; RUN: %python -c "open(r'%t/nul.cfg', 'wb').write(b'foo\x00bar\n')"
; RUN: not opt -passes=ejit-register-bitcode -ejit-multi-version-funcs=%t/nul.cfg -disable-output %t/no-entry.ll 2>&1 | FileCheck %s --check-prefix=NUL
; RUN: opt -passes=ejit-register-bitcode -ejit-multi-version-funcs=%t/valid.cfg -S %t/no-entry.ll | FileCheck %s --check-prefix=NO-ENTRY --implicit-check-not=ejit_register --implicit-check-not=.ejit.registry
;
; Validate even without any entries; never demand all listed names in a TU.
; NO-FILENAME: -ejit-multi-version-funcs: filename must not be empty
; READ: -ejit-multi-version-funcs: cannot read '{{.*}}missing.cfg':
; BAD: -ejit-multi-version-funcs: '{{.*}}bad.cfg':3: malformed function name
; OPERAND: -ejit-multi-version-funcs: '{{.*}}operand.cfg':1: malformed function name
; SIGNATURE: -ejit-multi-version-funcs: '{{.*}}signature.cfg':1: malformed function name
; INLINE: -ejit-multi-version-funcs: '{{.*}}inline-comment.cfg':1: malformed function name
; NUL: -ejit-multi-version-funcs: '{{.*}}nul.cfg':1: malformed function name
; NO-ENTRY: define void @ordinary()
;
;--- no-entry.ll
define void @ordinary() {
  ret void
}
;--- bad.cfg
# Line numbers include comments and blanks.

foo bar
;--- operand.cfg
@foo
;--- signature.cfg
foo()
;--- inline-comment.cfg
foo # Only full-line comments are supported.
;--- valid.cfg
entry_in_another_tu
_Z3foov
?foo@@YAXXZ
