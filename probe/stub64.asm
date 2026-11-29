; x64 entry and return stubs. They preserve every volatile register, because
; Special K is built with link-time code generation and its callers may rely on
; registers the calling convention would let a function change.
;
; The register block passed to C++ must match struct Regs in probe.h.

EXTERN probe_dispatch_enter:PROC
EXTERN probe_dispatch_leave:PROC
EXTERN g_probe_original:QWORD

SAVE_ALL MACRO
  push rax
  push rcx
  push rdx
  push r8
  push r9
  push r10
  push r11
  sub  rsp, 80h
  movups [rsp+20h], xmm0
  movups [rsp+30h], xmm1
  movups [rsp+40h], xmm2
  movups [rsp+50h], xmm3
  movups [rsp+60h], xmm4
  movups [rsp+70h], xmm5
ENDM

; Leaves the flags alone (lea, not add)
RESTORE_ALL MACRO
  movups xmm0, [rsp+20h]
  movups xmm1, [rsp+30h]
  movups xmm2, [rsp+40h]
  movups xmm3, [rsp+50h]
  movups xmm4, [rsp+60h]
  movups xmm5, [rsp+70h]
  lea  rsp, [rsp+80h]
  pop  r11
  pop  r10
  pop  r9
  pop  r8
  pop  rdx
  pop  rcx
  pop  rax
ENDM

.code

; Jumps on to the original with the stack untouched, so any signature works
probe_enter PROC
  SAVE_ALL
  lea  rcx, [rsp+20h]
  call probe_dispatch_enter
  test eax, eax
  RESTORE_ALL
  jnz  skip
  jmp  g_probe_original
skip:
  ret
probe_enter ENDP

; The original returns here when leave callbacks are on. The slot that held the
; return address is put back, and filled in by the dispatcher.
probe_leave PROC
  lea  rsp, [rsp-8]
  SAVE_ALL
  lea  rcx, [rsp+20h]
  call probe_dispatch_leave
  RESTORE_ALL
  ret
probe_leave ENDP

END
