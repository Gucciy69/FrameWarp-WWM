; SPDX-License-Identifier: MIT
; ABI-preserving x64 tail-jump forwarding thunks for System32\dxgi.dll exports.
; Fast path is a zero-overhead leaf tail jump; slow path is a separate PROC FRAME
; with proper Win64 unwind metadata (.allocstack / .endprolog).

OPTION CASEMAP:NONE

EXTERN g_dxgi_procs:QWORD
EXTERN fw_EnsureDxgiLoaded:PROC

.code

DEFINE_DXGI_THUNK MACRO name, slow_name, idx
    LOCAL fail_ret
    PUBLIC name
    ALIGN 16
name PROC
    lea r11, g_dxgi_procs
    mov rax, QWORD PTR [r11 + (idx * 8)]
    test rax, rax
    jz slow_name
    jmp rax
name ENDP

    ALIGN 16
slow_name PROC FRAME
    ; On entry RSP % 16 == 8; sub 88h makes RSP % 16 == 0 (16-byte aligned).
    sub rsp, 88h
    .allocstack 88h
    .endprolog
    mov QWORD PTR [rsp + 20h], rcx
    mov QWORD PTR [rsp + 28h], rdx
    mov QWORD PTR [rsp + 30h], r8
    mov QWORD PTR [rsp + 38h], r9
    movaps XMMWORD PTR [rsp + 40h], xmm0
    movaps XMMWORD PTR [rsp + 50h], xmm1
    movaps XMMWORD PTR [rsp + 60h], xmm2
    movaps XMMWORD PTR [rsp + 70h], xmm3
    call fw_EnsureDxgiLoaded
    movaps xmm3, XMMWORD PTR [rsp + 70h]
    movaps xmm2, XMMWORD PTR [rsp + 60h]
    movaps xmm1, XMMWORD PTR [rsp + 50h]
    movaps xmm0, XMMWORD PTR [rsp + 40h]
    mov r9, QWORD PTR [rsp + 38h]
    mov r8, QWORD PTR [rsp + 30h]
    mov rdx, QWORD PTR [rsp + 28h]
    mov rcx, QWORD PTR [rsp + 20h]
    add rsp, 88h
    lea r11, g_dxgi_procs
    mov rax, QWORD PTR [r11 + (idx * 8)]
    test rax, rax
    jz fail_ret
    jmp rax
fail_ret:
    mov eax, 80004005h ; E_FAIL
    ret
slow_name ENDP
ENDM

DEFINE_DXGI_THUNK fw_thunk_0,  fw_thunk_slow_0,  0
DEFINE_DXGI_THUNK fw_thunk_1,  fw_thunk_slow_1,  1
DEFINE_DXGI_THUNK fw_thunk_2,  fw_thunk_slow_2,  2
DEFINE_DXGI_THUNK fw_thunk_3,  fw_thunk_slow_3,  3
DEFINE_DXGI_THUNK fw_thunk_4,  fw_thunk_slow_4,  4
DEFINE_DXGI_THUNK fw_thunk_5,  fw_thunk_slow_5,  5
DEFINE_DXGI_THUNK fw_thunk_6,  fw_thunk_slow_6,  6
DEFINE_DXGI_THUNK fw_thunk_7,  fw_thunk_slow_7,  7
DEFINE_DXGI_THUNK fw_thunk_8,  fw_thunk_slow_8,  8
DEFINE_DXGI_THUNK fw_thunk_12, fw_thunk_slow_12, 12
DEFINE_DXGI_THUNK fw_thunk_13, fw_thunk_slow_13, 13
DEFINE_DXGI_THUNK fw_thunk_14, fw_thunk_slow_14, 14
DEFINE_DXGI_THUNK fw_thunk_15, fw_thunk_slow_15, 15
DEFINE_DXGI_THUNK fw_thunk_16, fw_thunk_slow_16, 16
DEFINE_DXGI_THUNK fw_thunk_17, fw_thunk_slow_17, 17
DEFINE_DXGI_THUNK fw_thunk_18, fw_thunk_slow_18, 18
DEFINE_DXGI_THUNK fw_thunk_19, fw_thunk_slow_19, 19

END
