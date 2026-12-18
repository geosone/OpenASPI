; Shared resident block-driver implementation; the small ASPIDSK/ASPIFDD
; front ends select ownership policy rather than duplicating request handling.
; DOS requests select a unit-table record before using the shared ASPI SRB.
; DOS-visible sector numbers are relative to the selected FAT volume; physical
; raw and track interfaces have their own explicit address rules.
;
; Keep BPB/media caches, access/lock state and raw-session ownership coherent:
; validate first, perform I/O, then publish successful state changes. FAT32 is
; advertised only for a qualified DOS kernel. Resident code/data precede
; resident_end; discovery, option parsing and banners after it are transient.
; See docs/block-ioctl.md and docs/block-access.md for the external contracts.

; Block device driver core shared by ASPIDSK.SYS and ASPIFDD.SYS.
;
; The including driver supplies msg_banner/msg_no_device for initialization,
; defines FDD_DRIVER for ASPIFDD ownership policy, and includes dos_aspi.inc
; and devreq.inc before this file. Banner labels may follow this include.
;
; ASPIDSK: one DOS unit per volume of a device (part_select: FAT partitions,
; then exFAT ones; primaries, then logical drives), or the whole medium of a
; superfloppy. ASPIFDD: one unit per device, its first volume. Sectors of
; 512, 1024 or 2048 bytes are passed to DOS unchanged (512 shl U_SHIFT, from
; READ CAPACITY at each volume load); DOS sizes its buffers by the largest BPB
; seen at INIT (sec_shift_max: media present then, or /SEC:n). A medium with
; larger sectors than that is refused (not ready); FreeDOS stays at 512.
; Raw RAW1 access, exFAT, track IOCTLs and SET PARAMETERS take 512 only.
; WRITE uses WRITE(10), WRITE WITH VERIFY uses WRITE AND VERIFY(10) (WRITE(10) + VERIFY(10) without it); a
; write-protected medium reports DOS error 00h. Each volume load reads the
; medium's MODE SENSE WP bit (XF_WPROT); writes to it then fail at once.
;
; ASPIFDD takes the type-00/07 devices with the removable bit whose INQUIRY
; names a known removable-media drive (fdd_models), ASPIDSK all other type-00
; and type-07 (MO) devices, so the two drivers never claim the same device.

MAX_UNITS       equ     16
CHUNK_SECTORS   equ     64              ; 32 KB per READ(10) of 512-byte sectors
MAX_SHIFT       equ     2               ; sectors of up to 512 shl 2 bytes

; unit table entry
; Per-unit persistent state, not a wire packet. U_START is a physical LBA;
; U_BPB is the active DOS view, U_DEFAULT_BPB the default logical parameters.
; MEDIA validates the cached view, BPB_OVERRIDE records explicit geometry,
; RAW_ACTIVE/WRITE reserve administrative access, and NOACCESS gates normal
; DOS block I/O. U_LOCKS counts accepted locks independently of these flags.
U_HA            equ     0
U_TARGET        equ     1
U_LUN           equ     2
U_FLAGS         equ     3
U_START         equ     4               ; dword: first sector of the volume
U_BPB           equ     8               ; 53-byte store, extended BPB for FAT32
U_DEFAULT_BPB   equ     61              ; installation-time extended BPB
U_LOCKS         equ     114
U_CAPACITY      equ     115
U_RAW_TOKEN     equ     119
U_XLEN          equ     121             ; dword: sectors of an exFAT volume
U_XFLAGS        equ     125
U_PART          equ     126             ; which volume of the device (part_select)
U_SHIFT         equ     127             ; sector size 512 shl n (READ CAPACITY)
UNIT_SIZE       equ     128

UF_REMOVABLE    equ     01h
UF_MEDIA        equ     02h
UF_RAW_ACTIVE   equ     04h
UF_RAW_WRITE    equ     08h
UF_FAT32        equ     10h
UF_NOACCESS     equ     20h            ; DOS block data I/O disabled by 47h
UF_BPB_OVERRIDE equ     40h            ; explicitly selected current DOS BPB
UF_EXFAT        equ     80h            ; exFAT volume for EXFAT.SYS, no DOS I/O

; Change not yet reported by MEDIA CHECK: seen first by EXFAT.SYS, or a
; removable UNIT ATTENTION. DOS data I/O waits for that report.
XF_CHANGED      equ     01h
; The medium's MODE SENSE header has WP set: writes fail at once with DOS
; error 00h, as the drive would refuse them. Probed with each volume load,
; cleared with the medium. A device without the bit just leaves it clear.
XF_WPROT        equ     02h
; The device is on a hot plug adapter (HA_U_HOTPLUG): another device can
; take its ASPI target, so MEDIA CHECK asks it even when it is fixed.
XF_HOTPLUG      equ     04h

; BPB offsets (from the boot sector offset 0Bh)
BPB_BYTES       equ     0
BPB_SPC         equ     2
BPB_RESERVED    equ     3
BPB_FATS        equ     5
BPB_ROOT        equ     6
BPB_TOTAL16     equ     8
BPB_MEDIA       equ     10
BPB_FATSIZE     equ     11
BPB_SPT         equ     13
BPB_HEADS       equ     15
BPB_HIDDEN      equ     17
BPB_TOTAL32     equ     21
BPB_SIZE        equ     25
BPB_STORE_SIZE  equ     53

DEV_ATTR        equ     08C2h           ; block, generic IOCTL/query, open/close,
                                       ; 32-bit sectors; no legacy IOCTL

driver_start:
        dd      0FFFFFFFFh
        dw      DEV_ATTR
        dw      strategy
        dw      interrupt
unit_count      db      0
        db      'EXF1'                  ; exFAT service for EXFAT.SYS
        dw      exfat_service
        db      0

request_ptr     dd      0
; ASPIFDD: units taken over from the BIOS's own drive letter (the LS-120 as
; A:) sit at the end of unit_table, from take_first on; DOS reaches them
; through the drive's DPB, which points at take_header instead of the
; driver DOS has the drive from. They give DOS no letter of their own.
take_first      db      MAX_UNITS
take_header     dd      0FFFFFFFFh
        dw      DEV_ATTR
        dw      strategy
        dw      interrupt
        db      0, 7 dup (0)
bpb_pointers    dw      MAX_UNITS dup (0)
unit_table      db      MAX_UNITS * UNIT_SIZE dup (0)
unit_ptr        dw      0               ; entry of the current request
; The sector size DOS's buffers hold (512 shl n): the largest of the units
; at INIT, or /SEC:n. A medium with larger sectors is refused afterwards.
sec_shift_max   db      0
sec_shift_grow  db      0               ; INIT: a larger medium raises it
capacity_fresh  db      0               ; READ CAPACITY done in this request
fat32_enabled   db      0
ioctl_bpb_size  dw      BPB_SIZE
volume_extent   dd      0               ; selected MBR partition length, or 0
media_id_value  db      23 dup (0)
media_id_primary dw     offset sector_buf + 512 ; after sector_buf; INIT sets
media_id_verify dw      offset sector_buf + 1024 ; them for larger sectors
media_id_offset dw      0
media_id_backup dd      0
media_id_target dd      0

; DOS's strategy entry only remembers ES:BX. The subsequent interrupt entry
; establishes DS=CS and dispatches using that request. Shared scratch storage
; assumes serialized requests; strategy is not the hardware-completion callback.
strategy proc far
        mov     word ptr cs:[request_ptr], bx
        mov     word ptr cs:[request_ptr+2], es
        ret
strategy endp

; Request lifecycle: save caller registers, establish DS=CS and switch to the
; resident stack before ASPI work. INIT bypasses unit selection; runtime commands
; resolve a unit before dispatch. The epilogue restores the original stack.
; Handlers return CF/AL; only this boundary publishes the DOS DONE/ERROR word.
interrupt proc far
        push    ax
        push    bx
        push    cx
        push    dx
        push    si
        push    di
        push    bp
        push    ds
        push    es
        push    cs
        pop     ds
        cld
        ; DOS calls block drivers with a small stack, and the ASPI manager
        ; needs more: a stack of our own
        mov     word ptr [caller_ss], ss
        mov     word ptr [caller_sp], sp
        cli
        push    cs
        pop     ss
        mov     sp, offset driver_stack_top
        sti
        les     bx, [request_ptr]
        mov     al, byte ptr es:[bx+RH_COMMAND]
        cmp     al, CMD_INIT
        jne     not_init
        jmp     init_request
not_init:
        mov     si, offset command_table
next_command:
        cmp     byte ptr [si], 0FFh
        je      unknown_command
        cmp     al, byte ptr [si]
        je      found_command
        add     si, 3
        jmp     next_command
found_command:
        call    select_unit
        jc      request_failed
        mov     byte ptr [aspi_attention], 0
        mov     byte ptr [capacity_fresh], 0
        les     bx, [request_ptr]
ifdef FDD_DRIVER
        mov     di, word ptr [unit_ptr]
        test    byte ptr [di+U_FLAGS], UF_RAW_ACTIVE
        jz      raw_normal_request
        cmp     byte ptr es:[bx+RH_COMMAND], CMD_IOCTL_QUERY
        je      raw_normal_request
        cmp     byte ptr es:[bx+RH_COMMAND], CMD_GEN_IOCTL
        jne     raw_request_busy
        cmp     byte ptr es:[bx+RH_IOCTL_CATEGORY], 80h
        je      raw_normal_request
; An ASPIFDD raw owner excludes ordinary filesystem traffic. Keep capability
; queries and RAW1 generic requests available so the owner can finish/release.
; Reject other commands here, before their handlers can refresh or write media.
raw_request_busy:
        mov     al, ERR_NOT_READY
        jmp     request_failed
raw_normal_request:
endif
        call    word ptr [si+1]
ifdef REQLOG
        pushf
        call    req_log
        popf
endif
        pushf
        call    latch_unit_attention
ifdef FDD_DRIVER
        call    note_request_time
endif
        popf
        jc      request_failed
        les     bx, [request_ptr]
        mov     word ptr es:[bx+RH_STATUS], ST_DONE
        jmp     short request_done
unknown_command:
        mov     al, ERR_UNKNOWN_CMD
request_failed:
        les     bx, [request_ptr]
        xor     ah, ah
        or      ax, ST_ERROR or ST_DONE
        mov     word ptr es:[bx+RH_STATUS], ax
request_done::
        cli
        mov     ss, word ptr cs:[caller_ss]
        mov     sp, word ptr cs:[caller_sp]
        sti
        pop     es
        pop     ds
        pop     bp
        pop     di
        pop     si
        pop     dx
        pop     cx
        pop     bx
        pop     ax
        ret
interrupt endp

; A current UNIT ATTENTION seen by any command of this request means a
; removable medium may have changed even if a later TEST UNIT READY succeeds.
; Drop the cached BPB/override and keep XF_CHANGED until MEDIA CHECK reports
; it. Fixed units only for MEDIUM MAY HAVE CHANGED (ASC 28h): a bus reset
; (29h) does not exchange their medium, a hot plugged device in their ASPI
; target (EUSBASPI /H, which keeps the device's removable bit) does.
; Preserves all registers except flags.
latch_unit_attention proc near
        cmp     byte ptr [aspi_attention], 0
        je      latch_attention_done
        mov     byte ptr [aspi_attention], 0
        push    di
        mov     di, word ptr [unit_ptr]
        test    byte ptr [di+U_FLAGS], UF_REMOVABLE
        jnz     latch_attention_unit
        cmp     byte ptr [aspi_attn_asc], 28h
        jne     latch_attention_fixed
latch_attention_unit:
        and     byte ptr [di+U_FLAGS], not (UF_MEDIA or UF_BPB_OVERRIDE)
        or      byte ptr [di+U_XFLAGS], XF_CHANGED
        and     byte ptr [di+U_XFLAGS], not XF_WPROT
        call    siblings_changed
latch_attention_fixed:
        pop     di
latch_attention_done:
        ret
latch_unit_attention endp

; The other units of DI's device (ASPIDSK: one per volume). SI = 0 starts;
; -> SI = the next one, CF when there is none. Preserves all else.
next_sibling proc near
        push    ax
        or      si, si
        jnz     sibling_advance
        mov     si, offset unit_table
        jmp     short sibling_check
sibling_advance:
        add     si, UNIT_SIZE
sibling_check:
        mov     al, byte ptr [unit_count]
        mov     ah, UNIT_SIZE
        mul     ah
        add     ax, offset unit_table
        cmp     si, ax
        jae     sibling_none
        cmp     si, di
        je      sibling_advance
        mov     al, byte ptr [si+U_HA]
        cmp     al, byte ptr [di+U_HA]
        jne     sibling_advance
        mov     al, byte ptr [si+U_TARGET]
        cmp     al, byte ptr [di+U_TARGET]
        jne     sibling_advance
        mov     al, byte ptr [si+U_LUN]
        cmp     al, byte ptr [di+U_LUN]
        jne     sibling_advance
        pop     ax
        clc
        ret
sibling_none:
        pop     ax
        stc
        ret
next_sibling endp

; DI's removable medium changed or left: so did the other volumes' units.
; Preserves all registers; returns CF clear.
siblings_changed proc near
        push    si
        xor     si, si
siblings_changed_next:
        call    next_sibling
        jc      siblings_changed_done
        and     byte ptr [si+U_FLAGS], not (UF_MEDIA or UF_BPB_OVERRIDE)
        or      byte ptr [si+U_XFLAGS], XF_CHANGED
        and     byte ptr [si+U_XFLAGS], not XF_WPROT
        jmp     short siblings_changed_next
siblings_changed_done:
        pop     si
        clc                                     ; nothing here fails
        ret
siblings_changed endp

; AX = PREVENT locks the other units of DI's device hold. Preserves all else.
sibling_locks proc near
        push    si
        xor     si, si
        xor     ax, ax
sibling_locks_next:
        call    next_sibling
        jc      sibling_locks_done
        add     al, byte ptr [si+U_LOCKS]
        adc     ah, 0
        jmp     short sibling_locks_next
sibling_locks_done:
        pop     si
        ret
sibling_locks endp

command_table:
        db      CMD_MEDIA_CHECK
        dw      media_check
        db      CMD_BUILD_BPB
        dw      build_bpb
        db      CMD_READ
        dw      read_request
        db      CMD_WRITE
        dw      write_request
        db      CMD_WRITE_VERIFY
        dw      write_verify_request
        db      CMD_OPEN
        dw      do_nothing
        db      CMD_CLOSE
        dw      do_nothing
        db      CMD_REMOVABLE
        dw      removable_request
        db      CMD_GEN_IOCTL
        dw      generic_ioctl
        db      CMD_IOCTL_QUERY
        dw      ioctl_query
        db      CMD_GET_LOGICAL
        dw      logical_mapping
        db      CMD_SET_LOGICAL
        dw      logical_mapping
        db      0FFh

ifdef REQLOG
; test builds (-DREQLOG): one line per DOS request, through INT 10h (DOS is
; busy): "  req cc uU tTTTT [mRR] [nNNNN sSSSS] [eEE]" (hex): command, unit,
; BIOS ticks, the media-check answer, READ/WRITE count and start, error
req_log proc near
        push    bp
        mov     bp, sp
        push    ax
        push    bx
        push    cx
        push    si
        push    es
        mov     ch, al                          ; DOS error, if CF
        les     bx, [request_ptr]
        mov     si, offset rl_m1
        call    rl_print
        mov     al, byte ptr es:[bx+RH_COMMAND]
        call    rl_hex8
        mov     si, offset rl_m2
        call    rl_print
        mov     al, byte ptr es:[bx+RH_UNIT]
        call    rl_hex8
        mov     si, offset rl_m3
        call    rl_print
        push    es
        xor     ax, ax
        mov     es, ax
        mov     ax, word ptr es:[046Ch]
        pop     es
        call    rl_hex16
        mov     al, byte ptr es:[bx+RH_COMMAND]
        cmp     al, CMD_MEDIA_CHECK
        jne     rl_not_mc
        mov     si, offset rl_m4
        call    rl_print
        mov     al, byte ptr es:[bx+RH_MEDIA_RET]
        call    rl_hex8
        jmp     short rl_error
rl_not_mc:
        cmp     al, CMD_READ
        je      rl_rw
        cmp     al, CMD_WRITE
        je      rl_rw
        cmp     al, CMD_WRITE_VERIFY
        jne     rl_error
rl_rw:
        mov     si, offset rl_m5
        call    rl_print
        mov     ax, word ptr es:[bx+RH_COUNT]
        call    rl_hex16
        mov     si, offset rl_m6
        call    rl_print
        mov     ax, word ptr es:[bx+RH_START]
        call    rl_hex16
rl_error:
        test    byte ptr [bp+4], 1              ; CF of the request
        jz      rl_end
        mov     si, offset rl_m7
        call    rl_print
        mov     al, ch
        call    rl_hex8
rl_end:
        mov     si, offset rl_m8
        call    rl_print
        pop     es
        pop     si
        pop     cx
        pop     bx
        pop     ax
        pop     bp
        ret
req_log endp

rl_print proc near
        mov     al, byte ptr [si]
        inc     si
        or      al, al
        jz      rl_print_done
        call    rl_putc
        jmp     short rl_print
rl_print_done:
        ret
rl_print endp

rl_hex16 proc near
        push    ax
        mov     al, ah
        call    rl_hex8
        pop     ax
        jmp     short rl_hex8
rl_hex16 endp

rl_hex8 proc near
        push    ax
        push    cx
        mov     cl, 4
        shr     al, cl
        call    rl_digit
        pop     cx
        pop     ax
        push    ax
        call    rl_digit
        pop     ax
        ret
rl_hex8 endp

rl_digit proc near
        and     al, 0Fh
        add     al, '0'
        cmp     al, '9'
        jbe     rl_putc
        add     al, 7
rl_digit endp

rl_putc proc near
        push    ax
        push    bx
        mov     ah, 0Eh
        xor     bx, bx
        int     10h
        pop     bx
        pop     ax
        ret
rl_putc endp

rl_m1   db      '  req ', 0
rl_m2   db      ' u', 0
rl_m3   db      ' t', 0
rl_m4   db      ' m', 0
rl_m5   db      ' n', 0
rl_m6   db      ' s', 0
rl_m7   db      ' e', 0
rl_m8   db      13, 10, 0
endif

do_nothing proc near
        clc
        ret
do_nothing endp

; Each unit has its own device, not alternate A:/B: mappings of one drive.
; DOS expects zero in the unit byte when no alternate mapping exists.
logical_mapping proc near
        mov     byte ptr es:[bx+RH_UNIT], 0
        clc
        ret
logical_mapping endp

; unit of the request -> unit_ptr, unit_ha/target/lun
select_unit proc near
        mov     al, byte ptr es:[bx+RH_UNIT]
        cmp     al, byte ptr [unit_count]
        jb      select_ok
        cmp     al, MAX_UNITS                   ; a taken-over unit?
        jae     select_bad
        cmp     al, byte ptr [take_first]
        jae     select_ok
select_bad:
        mov     al, ERR_UNKNOWN_UNIT
        stc
        ret
select_ok:
        mov     ah, UNIT_SIZE
        mul     ah
        add     ax, offset unit_table
        mov     di, ax
        mov     word ptr [unit_ptr], di
        mov     al, byte ptr [di+U_HA]
        mov     byte ptr [unit_ha], al
        mov     al, byte ptr [di+U_TARGET]
        mov     byte ptr [unit_target], al
        mov     al, byte ptr [di+U_LUN]
        mov     byte ptr [unit_lun], al
        clc
        ret
select_unit endp

;-----------------------------------------------------------------------------
; SCSI helpers
;-----------------------------------------------------------------------------

; READ(10) / WRITE(10) / WRITE AND VERIFY(10) / VERIFY(10): CX sectors at
; LBA DX:AX from or to the far buffer [xfer_buffer].  CF and AL = DOS error.
xfer_buffer     dw      0, 0
xfer_opcode     db      28h

read_sectors proc near
        mov     byte ptr [xfer_opcode], 28h
read_sectors endp

; Encode DX:AX LBA and CX sector count into big-endian READ/WRITE-family CDB
; fields. Payload bytes are count*512; VERIFY has no payload even though it uses
; the same LBA/count path. This transport helper does not add U_START or apply
; DOS volume policy; its caller must validate the chosen address space first.
xfer_sectors proc near
        cmp     byte ptr [xfer_opcode], 2Ah     ; WRITE / WRITE AND VERIFY
        je      xfer_write
        cmp     byte ptr [xfer_opcode], 2Eh
        jne     xfer_go
xfer_write:
        push    di
        mov     di, word ptr [unit_ptr]
        test    byte ptr [di+U_XFLAGS], XF_WPROT
        pop     di
        jz      xfer_go
        mov     al, ERR_WRITE_PROTECT           ; protected medium
        stc
        ret
xfer_go:
        push    ax
        push    cx
        mov     al, SRB_DIR_NONE
        cmp     byte ptr [xfer_opcode], 2Fh
        je      xfer_direction
        mov     al, SRB_DIR_IN
        cmp     byte ptr [xfer_opcode], 28h
        je      xfer_direction
        mov     al, SRB_DIR_OUT
xfer_direction:
        mov     cl, 10
        call    aspi_prepare
        pop     cx
        pop     ax
        push    ax
        mov     al, byte ptr [xfer_opcode]
        mov     byte ptr [srb+SRB_CDB], al
        pop     ax
        xchg    dl, dh
        mov     word ptr [srb+SRB_CDB+2], dx
        xchg    dl, dh
        xchg    al, ah
        mov     word ptr [srb+SRB_CDB+4], ax
        xchg    al, ah
        mov     byte ptr [srb+SRB_CDB+7], ch
        mov     byte ptr [srb+SRB_CDB+8], cl
        push    ax
        push    dx
        cmp     byte ptr [xfer_opcode], 2Fh
        je      xfer_submit                     ; VERIFY: no payload or pointer
        call    sector_bytes                    ; CX sectors -> DX:AX bytes
        mov     word ptr [srb+SRB_BufLen], ax
        mov     word ptr [srb+SRB_BufLen+2], dx
        mov     ax, word ptr [xfer_buffer]
        mov     word ptr [srb+SRB_BufPointer], ax
        mov     ax, word ptr [xfer_buffer+2]
        mov     word ptr [srb+SRB_BufPointer+2], ax
xfer_submit:
        call    call_aspi
        pop     dx
        pop     ax
        push    ax
        call    aspi_result
        jnc     read_sectors_ok
        call    sense_to_doserr
        pop     dx                              ; drop saved AX, keep error
        stc
        ret
read_sectors_ok:
        pop     ax
        ret
xfer_sectors endp

; CX sectors of the current unit -> DX:AX bytes. Preserves all else.
sector_bytes proc near
        push    cx
        push    di
        mov     di, word ptr [unit_ptr]
        mov     ax, cx
        xor     dx, dx
        mov     cl, byte ptr [di+U_SHIFT]
        add     cl, 9
sector_bytes_shift:
        shl     ax, 1
        rcl     dx, 1
        dec     cl
        jnz     sector_bytes_shift
        pop     di
        pop     cx
        ret
sector_bytes endp

; Bytes per sector of DI's unit -> AX. Preserves all else.
unit_bytes proc near
        push    cx
        mov     cl, byte ptr [di+U_SHIFT]
        mov     ax, 512
        shl     ax, cl
        pop     cx
        ret
unit_bytes endp

; CX sectors for one READ/WRITE(10) of DI's unit -> CX, at most 32 KB.
; Preserves all else.
chunk_limit proc near
        push    ax
        push    cx
        mov     ax, CHUNK_SECTORS
        mov     cl, byte ptr [di+U_SHIFT]
        shr     ax, cl
        pop     cx
        cmp     cx, ax
        jbe     chunk_limit_done
        mov     cx, ax
chunk_limit_done:
        pop     ax
        ret
chunk_limit endp

; TEST UNIT READY: CF and AL = sense key on failure
test_unit_ready proc near
        mov     al, SRB_DIR_NONE
        mov     cl, 6
        call    aspi_prepare
        call    call_aspi
        jmp     aspi_result
test_unit_ready endp

; MODE SENSE(6), header only (DBD, all pages, 4 bytes): WP of DI's medium ->
; XF_WPROT. A failure (no such page, no MODE SENSE) leaves it clear; a
; UNIT ATTENTION stays in aspi_attention for the request to latch. Preserves
; all registers except flags.
probe_wprot proc near
        push    ax
        push    cx
        and     byte ptr [di+U_XFLAGS], not XF_WPROT
        mov     byte ptr [wp_header+2], 0
        mov     al, SRB_DIR_IN
        mov     cl, 6
        call    aspi_prepare
        mov     byte ptr [srb+SRB_CDB], 1Ah
        mov     byte ptr [srb+SRB_CDB+1], 08h   ; DBD
        mov     byte ptr [srb+SRB_CDB+2], 3Fh
        mov     byte ptr [srb+SRB_CDB+4], 4
        mov     word ptr [srb+SRB_BufLen], 4
        mov     word ptr [srb+SRB_BufPointer], offset wp_header
        mov     word ptr [srb+SRB_BufPointer+2], cs
        call    call_aspi
        call    aspi_result
        jc      probe_wprot_done
        test    byte ptr [wp_header+2], 80h     ; device-specific: WP
        jz      probe_wprot_done
        or      byte ptr [di+U_XFLAGS], XF_WPROT
probe_wprot_done:
        pop     cx
        pop     ax
        ret
probe_wprot endp

wp_header       db      4 dup (0)

        include common/dos/block_capacity.inc

; Load BPB/volume mapping for DI's unit; CF if no supported volume is usable.
; Distinguish a superfloppy from
; an MBR-selected FAT extent; on failure do not leave old MEDIA/FAT32/override
; flags advertising a previously inserted disk. Empty removable drives may
; remain installed even though no usable volume can currently be loaded.
load_volume proc near
        and     byte ptr [di+U_FLAGS], not (UF_MEDIA or UF_FAT32 or UF_BPB_OVERRIDE)
        mov     word ptr [volume_extent], 0
        mov     word ptr [volume_extent+2], 0
        mov     byte ptr [part_missing], 1      ; until part_select finds it
        cmp     byte ptr [capacity_fresh], 0    ; the request just read it
        jne     load_capacity
        call    block_read_capacity             ; the sector size (U_SHIFT)
        jnc     load_capacity
        jmp     load_failed
load_capacity:
        mov     byte ptr [capacity_fresh], 0
        mov     word ptr [xfer_buffer], offset sector_buf
        mov     word ptr [xfer_buffer+2], cs
        xor     ax, ax
        xor     dx, dx
        mov     cx, 1
        and     byte ptr [di+U_XFLAGS], not XF_WPROT
        call    read_sectors
        jnc     load_sector0
        jmp     load_failed
load_sector0:
        call    probe_wprot                     ; a medium: protected?
        cmp     word ptr [sector_buf+510], 0AA55h
        je      load_signed
        jmp     load_bad
load_signed:
        ; a boot sector (superfloppy): jump and 512 bytes per sector
        call    check_boot_sector
        jc      load_not_boot
        jmp     load_boot_ok
load_not_boot:
        call    is_exfat_boot                   ; an exFAT superfloppy:
        jne     load_table                      ; exfat_detect's (volume 0)
        cmp     byte ptr [di+U_PART], 0
        jne     load_exfat_super                ; part_missing still 1
        mov     byte ptr [part_missing], 0
load_exfat_super:
        jmp     load_bad
load_table:
        ; a partition table: volume U_PART of part_select
        mov     byte ptr [part_mbr_ready], 1
        call    part_select                     ; DX:AX start, part_len/type
        mov     byte ptr [part_mbr_ready], 0
        jc      load_failed
        cmp     byte ptr [part_type], 07h       ; exFAT: load_volume_x looks
        je      load_bad
        ; Reject empty/wrapping extents before reading a selected partition.
        mov     word ptr [part_lba], ax
        mov     word ptr [part_lba+2], dx
        mov     ax, word ptr [part_len]
        mov     dx, word ptr [part_len+2]
        mov     word ptr [volume_extent], ax
        mov     word ptr [volume_extent+2], dx
        mov     bx, ax
        or      bx, dx
        jz      load_bad
        sub     ax, 1
        sbb     dx, 0
        add     ax, word ptr [part_lba]
        adc     dx, word ptr [part_lba+2]
        jc      load_bad
        mov     ax, word ptr [part_lba]
        mov     dx, word ptr [part_lba+2]
        mov     bx, ax
        or      bx, dx
        jz      load_bad
        mov     word ptr [di+U_START], ax
        mov     word ptr [di+U_START+2], dx
        mov     cx, 1
        call    read_sectors
        jc      load_failed
        cmp     word ptr [sector_buf+510], 0AA55h
        jne     load_bad
        call    check_boot_sector
        jc      load_bad
        jmp     short load_copy
load_bad:
        mov     al, ERR_UNKNOWN_MEDIA
load_failed:
        stc
        ret
load_boot_ok:
        ; a superfloppy has one volume
        cmp     byte ptr [di+U_PART], 0
        je      load_boot_first
        mov     byte ptr [part_missing], 1
        jmp     short load_bad
load_boot_first:
        mov     word ptr [di+U_START], 0
        mov     word ptr [di+U_START+2], 0
load_copy:
        ; A BPB must not expose sectors outside the selected MBR extent.
        mov     ax, word ptr [sector_buf+0Bh+BPB_TOTAL16]
        xor     dx, dx
        or      ax, ax
        jnz     load_extent_total
        mov     ax, word ptr [sector_buf+0Bh+BPB_TOTAL32]
        mov     dx, word ptr [sector_buf+0Bh+BPB_TOTAL32+2]
load_extent_total:
        mov     bx, ax
        or      bx, dx
        jz      load_bad
        mov     bx, word ptr [volume_extent]
        or      bx, word ptr [volume_extent+2]
        jz      load_extent_ok
        cmp     dx, word ptr [volume_extent+2]
        ja      load_bad
        jb      load_extent_ok
        cmp     ax, word ptr [volume_extent]
        jbe     load_extent_ok
        jmp     load_bad
; The candidate boot/BPB passed this load's checks. Copy the extended store,
; then zero the FAT32-only tail for FAT12/16 so boot-code bytes cannot become
; logical parameters. Replace hidden sectors with the selected physical start
; before publishing MEDIA. Later callers still enforce their own capacity bounds.
load_extent_ok:
        push    di
        push    es
        push    cs
        pop     es
        lea     di, [di+U_BPB]
        mov     si, offset sector_buf+0Bh
        mov     cx, BPB_STORE_SIZE
        rep     movsb
        pop     es
        pop     di
        cmp     word ptr [di+U_BPB+BPB_FATSIZE], 0
        jne     load_fat16
        or      byte ptr [di+U_FLAGS], UF_FAT32
        jmp     short load_hidden
load_fat16:
        ; FAT12/16 has no FAT32 extension; never expose boot-code bytes as BPB.
        push    di
        push    es
        push    cs
        pop     es
        lea     di, [di+U_BPB+BPB_SIZE]
        xor     ax, ax
        mov     cx, BPB_STORE_SIZE-BPB_SIZE
        rep     stosb
        pop     es
        pop     di
load_hidden:
        ; hidden sectors: where the volume starts
        mov     ax, word ptr [di+U_START]
        mov     word ptr [di+U_BPB+BPB_HIDDEN], ax
        mov     ax, word ptr [di+U_START+2]
        mov     word ptr [di+U_BPB+BPB_HIDDEN+2], ax
        or      byte ptr [di+U_FLAGS], UF_MEDIA
        clc
        ret
load_volume endp

; The volumes of a device, numbered for U_PART: first the FAT partitions
; (FAT12/16, FAT32 when the kernel has it), then the exFAT ones (type 07h,
; checked by exfat_detect); each time the four primary entries in table
; order, then the logical drives along the first extended partition's chain.
; Volume 0 is thus the first FAT partition, as before multiple volumes.
; DI = unit -> CF clear: DX:AX = absolute start, part_len, part_type.
; CF set: AL = DOS error, and part_missing = 1 when there is no such volume
; (or the table cannot be followed), 0 when the caller may try the next.
; Uses sector_buf.
part_want       db      0
part_pass       db      0
part_idx        db      0
part_guard      db      0
part_missing    db      0
part_mbr_ready  db      0               ; sector_buf holds a checked MBR
part_type       db      0
part_len        dd      0
part_lba        dd      0
part_base       dd      0               ; LBA of the table being read
part_ext        dd      0               ; first extended partition

part_select proc near
        mov     byte ptr [part_missing], 0
        mov     al, byte ptr [di+U_PART]
        mov     byte ptr [part_want], al
        mov     byte ptr [part_pass], 0
ps_pass:
        xor     ax, ax
        xor     dx, dx
        mov     word ptr [part_ext], ax
        mov     word ptr [part_ext+2], ax
        call    ps_read                         ; the MBR
        jnc     ps_mbr
        jmp     ps_failed
ps_mbr:
        mov     byte ptr [part_idx], 0
ps_primary:
        mov     al, byte ptr [part_idx]
        mov     ah, 16
        mul     ah
        add     ax, offset sector_buf+1BEh
        mov     si, ax
        mov     al, byte ptr [si+4]
        call    ps_candidate
        jne     ps_primary_ext
        call    ps_take
        jc      ps_primary_ext
        jmp     ps_found
ps_primary_ext:
        mov     al, byte ptr [si+4]
        call    ps_is_extended
        jne     ps_primary_next
        mov     ax, word ptr [part_ext]
        or      ax, word ptr [part_ext+2]
        jnz     ps_primary_next
        mov     ax, word ptr [si+8]
        mov     word ptr [part_ext], ax
        mov     ax, word ptr [si+10]
        mov     word ptr [part_ext+2], ax
ps_primary_next:
        inc     byte ptr [part_idx]
        cmp     byte ptr [part_idx], 4
        jb      ps_primary
        ; the logical drives: entry 0 of each EBR is a volume (relative to
        ; that EBR), entry 1 links the next EBR (relative to the extended
        ; partition)
        mov     ax, word ptr [part_ext]
        mov     dx, word ptr [part_ext+2]
        mov     bx, ax
        or      bx, dx
        jz      ps_next_pass
        mov     byte ptr [part_guard], 64
ps_ebr:
        call    ps_read
        jc      ps_failed
        mov     si, offset sector_buf+1BEh
        mov     al, byte ptr [si+4]
        call    ps_candidate
        jne     ps_link
        call    ps_take
        jnc     ps_found
ps_link:
        mov     si, offset sector_buf+1CEh
        mov     al, byte ptr [si+4]
        call    ps_is_extended
        jne     ps_next_pass
        mov     ax, word ptr [si+8]
        mov     dx, word ptr [si+10]
        mov     bx, ax
        or      bx, dx
        jz      ps_next_pass
        add     ax, word ptr [part_ext]
        adc     dx, word ptr [part_ext+2]
        jc      ps_bad
        dec     byte ptr [part_guard]
        jnz     ps_ebr
        jmp     short ps_bad                    ; a loop in the chain
ps_next_pass:
        inc     byte ptr [part_pass]
        cmp     byte ptr [part_pass], 2
        jae     ps_bad
        jmp     ps_pass
ps_found:
        mov     al, byte ptr [si+4]
        mov     byte ptr [part_type], al
        mov     ax, word ptr [si+12]
        mov     word ptr [part_len], ax
        mov     ax, word ptr [si+14]
        mov     word ptr [part_len+2], ax
        mov     ax, word ptr [si+8]
        mov     dx, word ptr [si+10]
        add     ax, word ptr [part_base]
        adc     dx, word ptr [part_base+2]
        jc      ps_bad
        clc
        ret
ps_bad:
        mov     al, ERR_UNKNOWN_MEDIA
ps_failed:
        mov     byte ptr [part_missing], 1
        stc
        ret
part_select endp

; read the table at DX:AX (part_base) into sector_buf; CF and AL on failure
ps_read proc near
        mov     word ptr [part_base], ax
        mov     word ptr [part_base+2], dx
        ; the MBR still in sector_buf from the caller: not read again
        cmp     byte ptr [part_mbr_ready], 0
        je      ps_read_sector
        push    ax
        or      ax, dx
        pop     ax
        jnz     ps_read_other
        clc
        ret
ps_read_other:
        mov     byte ptr [part_mbr_ready], 0    ; sector_buf overwritten
ps_read_sector:
        mov     word ptr [xfer_buffer], offset sector_buf
        mov     word ptr [xfer_buffer+2], cs
        mov     cx, 1
        call    read_sectors
        jc      ps_read_done
        cmp     word ptr [sector_buf+510], 0AA55h
        je      ps_read_done
        mov     al, ERR_UNKNOWN_MEDIA
        stc
ps_read_done:
        ret
ps_read endp

; partition type AL a volume of this pass? ZF
ps_candidate proc near
        cmp     byte ptr [part_pass], 0
        je      ps_fat
        cmp     al, 07h
        ret
ps_fat:
        cmp     al, 01h                         ; FAT12
        je      ps_candidate_done
        cmp     al, 04h                         ; FAT16 < 32 MB
        je      ps_candidate_done
        cmp     al, 06h                         ; FAT16
        je      ps_candidate_done
        cmp     al, 0Eh                         ; FAT16 LBA
        je      ps_candidate_done
        cmp     byte ptr [fat32_enabled], 0
        je      ps_not_fat32
        cmp     al, 0Bh                         ; FAT32
        je      ps_candidate_done
        cmp     al, 0Ch                         ; FAT32 LBA
ps_candidate_done:
        ret
ps_not_fat32:
        push    ax
        mov     ah, 1
        or      ah, ah                          ; ZF clear
        pop     ax
        ret
ps_candidate endp

; partition type AL an extended partition (05h, 0Fh, 85h)? ZF
ps_is_extended proc near
        cmp     al, 05h
        je      ps_extended_done
        cmp     al, 0Fh
        je      ps_extended_done
        cmp     al, 85h
ps_extended_done:
        ret
ps_is_extended endp

; a volume of this pass: the wanted one? CF clear if so
ps_take proc near
        cmp     byte ptr [part_want], 0
        je      ps_take_done                    ; CF clear
        dec     byte ptr [part_want]
        stc
ps_take_done:
        ret
ps_take endp

; sector_buf contains a supported FAT boot sector? CF set on rejection.
; Check the sector envelope and basic BPB geometry before publishing a view.
; A valid signature alone does not establish FAT layout. Cluster size must have
; one set bit and fit the supported range; FAT32 requires separate size/auxiliary
; checks plus a qualified DOS kernel. This routine consumes sector_buf, not disk.
check_boot_sector proc near
        mov     al, byte ptr [sector_buf]
        cmp     al, 0EBh
        je      check_bpb
        cmp     al, 0E9h
        jne     check_no
check_bpb:
        call    unit_bytes
        cmp     word ptr [sector_buf+0Bh+BPB_BYTES], ax
        jne     check_no
        cmp     byte ptr [sector_buf+0Bh+BPB_SPC], 0
        je      check_no
        mov     al, byte ptr [sector_buf+0Bh+BPB_SPC]
        cmp     al, 128
        ja      check_no
        mov     ah, al
        dec     ah
        test    al, ah
        jnz     check_no
        cmp     byte ptr [sector_buf+0Bh+BPB_FATS], 0
        je      check_no
        cmp     word ptr [sector_buf+0Bh+BPB_FATSIZE], 0   ; 0: FAT32
        jne     check_yes
        cmp     byte ptr [fat32_enabled], 0
        je      check_no
        cmp     word ptr [sector_buf+17], 0       ; FAT32 has no fixed root
        jne     check_no
        cmp     word ptr [sector_buf+19], 0
        jne     check_no
        cmp     word ptr [sector_buf+42], 0       ; filesystem version 0
        jne     check_no
        mov     ax, word ptr [sector_buf+36]
        or      ax, word ptr [sector_buf+38]
        jz      check_no
        mov     ax, word ptr [sector_buf+32]
        or      ax, word ptr [sector_buf+34]
        jz      check_no
        cmp     word ptr [sector_buf+44], 2       ; root cluster >= 2
        jae     check_fat32_size
        cmp     word ptr [sector_buf+46], 0
        je      check_no
check_fat32_size:
        call    validate_fat32_aux
        jc      check_no
        call    validate_fat32_size
        ret
check_yes:
        clc
        ret
check_no:
        stc
        ret
check_boot_sector endp

; Validate FAT32 metadata/data arithmetic before handing the extended BPB
; to DOS. BX:DX and other scratch registers may change; DI/BP are retained.
validate_fat32_size proc near
        mov     ax, word ptr [sector_buf+14]
        or      ax, ax
        jnz     fat32_reserved_present
        stc
        ret
fat32_reserved_present:
        cmp     byte ptr [sector_buf+16], 2
        jbe     fat32_copies_valid
        stc
        ret
fat32_copies_valid:
        mov     bx, word ptr [sector_buf+32]
        mov     dx, word ptr [sector_buf+34]
        sub     bx, ax
        sbb     dx, 0
        jnc     fat32_data_left
        jmp     fat32_size_bad
fat32_data_left:
        xor     ax, ax
        mov     al, byte ptr [sector_buf+16]
        mov     si, ax
fat32_subtract_fat:
        sub     bx, word ptr [sector_buf+36]
        sbb     dx, word ptr [sector_buf+38]
        jc      fat32_size_bad
        dec     si
        jnz     fat32_subtract_fat
        mov     cl, byte ptr [sector_buf+13]
; DX:BX holds the data-sector count. SPC was already
; qualified as a nonzero power of two. Repeated paired right shifts divide this
; 32-bit value by SPC without a 16-bit DIV overflow or an implicit truncation.
fat32_clusters:
        cmp     cl, 1
        jbe     fat32_cluster_count
        shr     dx, 1
        rcr     bx, 1
        shr     cl, 1
        jmp     short fat32_clusters
fat32_cluster_count:
        cmp     dx, 1000h
        jae     fat32_size_bad
        cmp     dx, 0FFFh
        jne     fat32_min_clusters
        cmp     bx, 0FFF5h
        jae     fat32_size_bad
fat32_min_clusters:
        or      dx, dx
        jnz     fat32_check_root
        cmp     bx, 0FFF5h
        jb      fat32_size_bad
; Cluster numbers start at 2, so cluster_count+1 is the highest data-cluster
; number. Compare the root against that bound; the next increment below includes
; both reserved FAT entries when testing the table's storage capacity.
fat32_check_root:
        add     bx, 1
        adc     dx, 0
        cmp     word ptr [sector_buf+46], dx
        ja      fat32_size_bad
        jb      fat32_check_fat_entries
        cmp     word ptr [sector_buf+44], bx
        ja      fat32_size_bad
; A FAT32 sector holds bytes/4 entries (128 for 512 bytes): shift FAT sectors
; left 7+U_SHIFT bits and compare against cluster_count+2. If the high word of FAT sectors is
; already >=20h, capacity covers the supported cluster range; avoid overflowing
; a 32-bit shift just to prove a bound that is already satisfied.
fat32_check_fat_entries:
        add     bx, 1
        adc     dx, 0
        mov     ax, word ptr [sector_buf+36]
        mov     cx, word ptr [sector_buf+38]
        cmp     cx, 20h                        ; already covers max FAT32 clusters
        jae     fat32_size_ok
        push    ax
        mov     al, byte ptr [di+U_SHIFT]
        add     al, 7
        xor     ah, ah
        mov     si, ax
        pop     ax
fat32_entry_count:
        shl     ax, 1
        rcl     cx, 1
        dec     si
        jnz     fat32_entry_count
        cmp     cx, dx
        jb      fat32_size_bad
        ja      fat32_size_ok
        cmp     ax, bx
        jb      fat32_size_bad
fat32_size_ok:
        clc
        ret
fat32_size_bad:
        stc
        ret
validate_fat32_size endp

; Validate BPB references/flags, not the contents of FSINFO or backup sectors.
; FSINFO FFFFh means absent; otherwise it must be nonzero and inside reserved
; sectors. Backup 0/FFFFh means absent. With FAT mirroring disabled, the low
; nibble selects an existing FAT; reserved flag bits must not acquire meaning.
validate_fat32_aux proc near
        mov     ax, word ptr [sector_buf+48]
        cmp     ax, 0FFFFh
        je      fat32_aux_backup
        or      ax, ax
        jz      fat32_aux_bad
        cmp     ax, word ptr [sector_buf+14]
        jae     fat32_aux_bad
fat32_aux_backup:
        mov     ax, word ptr [sector_buf+50]
        cmp     ax, 0FFFFh
        je      fat32_aux_flags
        or      ax, ax
        jz      fat32_aux_flags
        cmp     ax, word ptr [sector_buf+14]
        jae     fat32_aux_bad
fat32_aux_flags:
        mov     ax, word ptr [sector_buf+40]
        or      ah, ah
        jnz     fat32_aux_bad
        test    al, 70h
        jnz     fat32_aux_bad
        test    al, 80h
        jz      fat32_aux_ok
        and     al, 0Fh
        cmp     al, byte ptr [sector_buf+16]
        jae     fat32_aux_bad
fat32_aux_ok:
        clc
        ret
fat32_aux_bad:
        stc
        ret
validate_fat32_aux endp

;-----------------------------------------------------------------------------
; requests
;-----------------------------------------------------------------------------

; 1 unchanged, 0 don't know, 0FFh changed
; A media-check answer is not a data transfer. Return the DOS change hint in
; RH_MEDIA_RET with a successful request envelope; failed readiness invalidates
; the cached view. ASPIFDD asks DOS to recheck removable media even after READY,
; because a successful readiness test alone does not identify the inserted disk,
; except within 2 s of the unit's last request (DOS's own rule for floppy
; drives without a change line): a disk swapped that fast still gives the
; drive's UNIT ATTENTION, and DOS would otherwise read the boot sector again
; before every access.
; A UNIT ATTENTION latched by an earlier request is reported once as changed.
media_check proc near
        mov     di, word ptr [unit_ptr]
        mov     ah, 0FFh
        test    byte ptr [di+U_XFLAGS], XF_CHANGED
        jz      media_check_dos
        and     byte ptr [di+U_XFLAGS], not XF_CHANGED
        jmp     short media_check_done
media_check_dos:
        mov     ah, 1
        test    byte ptr [di+U_FLAGS], UF_REMOVABLE
        jnz     media_check_removable
        test    byte ptr [di+U_FLAGS], UF_MEDIA
        jz      media_check_fixed_gone
        test    byte ptr [di+U_XFLAGS], XF_HOTPLUG
        jz      media_check_done
        jmp     short media_check_removable    ; hot plug: still the same?
media_check_fixed_gone:
        mov     ah, 0                          ; invalidated fixed unit needs BPB
        jmp     short media_check_done
media_check_removable:
        push    es
        push    bx
        call    test_unit_ready
        pop     bx
        pop     es
ifdef FDD_DRIVER
        mov     ah, 0                           ; removable media: ask DOS
        jc      media_check_not_ready
        test    byte ptr [di+U_FLAGS], UF_MEDIA ; ... unless a volume is
        jz      media_check_done                ; loaded and was just used
        call    recent_request
        jc      media_check_done
        mov     ah, 1
        jmp     short media_check_done
media_check_not_ready:
else
        mov     ah, 1
        jnc     media_check_done
endif
        and     byte ptr [di+U_FLAGS], not (UF_MEDIA or UF_BPB_OVERRIDE)
        call    siblings_changed
        mov     ah, 0FFh                        ; UNIT ATTENTION, no medium
        mov     byte ptr [aspi_attention], 0    ; reported now, do not latch again
media_check_done:
        mov     byte ptr es:[bx+RH_MEDIA_RET], ah
        clc
        ret
media_check endp

ifdef FDD_DRIVER
; BIOS ticks of the last completed request and its unit
last_request_tick dw    0
last_request_unit dw    0

; after a request of unit_ptr: remember when. Preserves registers and flags.
note_request_time proc near
        pushf
        push    ax
        push    es
        xor     ax, ax
        mov     es, ax
        mov     ax, word ptr es:[046Ch]
        mov     word ptr [last_request_tick], ax
        mov     ax, word ptr [unit_ptr]
        mov     word ptr [last_request_unit], ax
        pop     es
        pop     ax
        popf
        ret
note_request_time endp

; CF clear when unit DI had the last request, less than 2 s (36 ticks) ago.
; Preserves registers.
recent_request proc near
        push    ax
        push    es
        cmp     di, word ptr [last_request_unit]
        jne     recent_no
        xor     ax, ax
        mov     es, ax
        mov     ax, word ptr es:[046Ch]
        sub     ax, word ptr [last_request_tick]
        cmp     ax, 36
        jae     recent_no
        clc
        jmp     short recent_done
recent_no:
        stc
recent_done:
        pop     es
        pop     ax
        ret
recent_request endp
endif

; Return a resident FAR BPB pointer, not a pointer to scratch/caller storage.
; Reuse an explicitly selected BPB only while MEDIA still validates it. Otherwise
; refresh the medium; ASPIFDD's blank-media placeholder keeps the unit reachable
; for raw tools without granting normal block access to an unrecognized volume.
build_bpb proc near
        mov     di, word ptr [unit_ptr]
        test    byte ptr [di+U_FLAGS], UF_BPB_OVERRIDE
        jz      build_bpb_refresh
        test    byte ptr [di+U_FLAGS], UF_MEDIA
        jnz     build_bpb_ready
build_bpb_refresh:
        test    byte ptr [di+U_FLAGS], UF_REMOVABLE
        jnz     build_bpb_read
        test    byte ptr [di+U_FLAGS], UF_MEDIA
        jnz     build_bpb_ready
build_bpb_read:
        push    es
        push    bx
        call    load_volume_x
        pop     bx
        pop     es
        jc      build_bpb_failed
        test    byte ptr [di+U_FLAGS], UF_EXFAT
        jz      build_bpb_ready
        ; exFAT: EXFAT.SYS takes the drive letter over; DOS cannot use it.
        ; With EXFAT.SYS the current DOS operation sees an empty disk.
        call    exfat_notify
        mov     ax, word ptr [exfat_callback]
        or      ax, word ptr [exfat_callback+2]
        jnz     build_bpb_ready
        mov     al, ERR_UNKNOWN_MEDIA
        stc
        ret
build_bpb_failed:
ifdef FDD_DRIVER
        cmp     al, ERR_UNKNOWN_MEDIA
        jne     build_bpb_not_ready
        ; Keep the DOS unit addressable after exchanging a formatted disk for
        ; a blank one. Normal sector requests still require a valid volume;
        ; the placeholder enables checked raw IOCTL formatting/copying only.
        push    di
        push    es
        push    cs
        pop     es
        lea     di, [di+U_BPB]
        mov     si, offset default_bpb
        mov     cx, BPB_STORE_SIZE
        rep     movsb
        pop     es
        pop     di
        jmp     short build_bpb_ready
build_bpb_not_ready:
endif
        mov     al, ERR_NOT_READY
        ret
build_bpb_ready:
        lea     ax, [di+U_BPB]
        mov     word ptr es:[bx+RH_BPB_PTR], ax
        mov     word ptr es:[bx+RH_BPB_PTR+2], cs
        clc
        ret
build_bpb endp

read_request proc near
        mov     byte ptr [rw_opcode], 28h               ; READ(10)
        jmp     short rw_request
read_request endp

write_request proc near
        mov     byte ptr [rw_opcode], 2Ah               ; WRITE(10)
        jmp     short rw_request
write_request endp

write_verify_request proc near
        mov     byte ptr [rw_opcode], 2Eh               ; WRITE AND VERIFY(10)
        jmp     short rw_request
write_verify_request endp

rw_opcode       db      0
rw_verify_after_write db 0

; READ, WRITE, WRITE WITH VERIFY: RH_COUNT sectors from RH_START
; DOS sector requests are volume-relative. Validate the entire requested
; range before adding U_START and splitting into transport chunks. Only advance
; LBA/buffer and completed count after the chunk (including VERIFY) succeeds.
; Fallback from WRITE AND VERIFY requires checked unsupported-command sense;
; a host/controller error must not cause a speculative repeat write.
rw_request proc near
        mov     byte ptr [rw_verify_after_write], 0
        cmp     byte ptr es:[bx+RH_LENGTH], 16h
        jae     read_header_ready
        ; RH_COUNT is outside a short request: do not overwrite its tail.
        mov     al, 5
        stc
        ret
read_header_ready:
        mov     di, word ptr [unit_ptr]
        test    byte ptr [di+U_FLAGS], UF_NOACCESS
        jz      read_access_allowed
        mov     al, ERR_GENERAL
        jmp     read_error
read_access_allowed:
        test    byte ptr [di+U_FLAGS], UF_EXFAT
        jz      read_not_exfat
        jmp     exfat_rw                        ; empty and write-protected
read_not_exfat:
        ; DOS still holds the old DPB until MEDIA CHECK reports the change
        test    byte ptr [di+U_XFLAGS], XF_CHANGED
        jnz     read_no_media
        test    byte ptr [di+U_FLAGS], UF_MEDIA
        jnz     read_have_media
        ; after MEDIA CHECK reported a change DOS reads the FAT before it
        ; asks for the BPB: load the new medium here (also a fixed disk
        ; that a hot plugged device replaced)
        test    byte ptr [di+U_FLAGS], UF_REMOVABLE
        jnz     read_load_new
        test    byte ptr [di+U_XFLAGS], XF_HOTPLUG
        jz      read_no_media
read_load_new:
        push    es
        push    bx
        call    load_volume_x
        pop     bx
        pop     es
        jnc     read_loaded
        jmp     read_error
read_loaded:
        test    byte ptr [di+U_FLAGS], UF_EXFAT
        jz      read_have_media
        call    exfat_notify
        jmp     exfat_rw
read_no_media:
        mov     al, ERR_NOT_READY
        jmp     read_error
read_have_media:
        cmp     word ptr es:[bx+RH_COUNT], 0
        jne     read_nonempty
        clc
        ret
read_nonempty:
        mov     ax, word ptr es:[bx+RH_BUFFER]
        mov     word ptr [xfer_buffer], ax
        mov     ax, word ptr es:[bx+RH_BUFFER+2]
        mov     word ptr [xfer_buffer+2], ax
        mov     ax, word ptr es:[bx+RH_START]
        xor     dx, dx
        cmp     ax, 0FFFFh
        jne     read_start_ready
        cmp     byte ptr es:[bx+RH_LENGTH], 1Eh
        jb      read_bad_packet
        mov     ax, word ptr es:[bx+RH_START32]
        mov     dx, word ptr es:[bx+RH_START32+2]
read_start_ready:
        ; Validate the complete volume-relative request before any transfer.
        ; Reject 32-bit carry and crossings into another partition.
        mov     cx, word ptr [di+U_BPB+BPB_TOTAL16]
        xor     bp, bp
        or      cx, cx
        jnz     read_volume_limit
        mov     cx, word ptr [di+U_BPB+BPB_TOTAL32]
        mov     bp, word ptr [di+U_BPB+BPB_TOTAL32+2]
read_volume_limit:
        push    ax
        push    dx
        add     ax, word ptr es:[bx+RH_COUNT]
        adc     dx, 0
        jc      read_range_stack
        cmp     dx, bp
        ja      read_range_stack
        jb      read_range_ok
        cmp     ax, cx
        ja      read_range_stack
read_range_ok:
        pop     dx
        pop     ax
        add     ax, word ptr [di+U_START]
        adc     dx, word ptr [di+U_START+2]
        jc      read_range_error
        push    ax
        push    dx
        mov     si, word ptr es:[bx+RH_COUNT]
        dec     si
        add     ax, si
        adc     dx, 0
        pop     dx
        pop     ax
        jc      read_range_error
        jmp     short read_validated
read_range_stack:
        pop     dx
        pop     ax
read_range_error:
        mov     al, ERR_NOT_FOUND
        jmp     read_error
read_bad_packet:
        mov     al, 5
        jmp     read_error
read_validated:
        mov     si, word ptr es:[bx+RH_COUNT]   ; sectors left
read_loop:
        or      si, si
        jz      read_done
        mov     cx, si
        call    chunk_limit
read_chunk:
        push    es
        push    bx
        push    ax
        mov     al, byte ptr [rw_opcode]
        mov     byte ptr [xfer_opcode], al
        pop     ax
        ; xfer_sectors returns errors in AL and may clobber DX. A rejected
        ; WRITE AND VERIFY must retry the exact original LBA, not those
        ; error registers. Keep it independently until the chunk succeeds.
        push    ax
        push    dx
        call    xfer_sectors
        jnc     read_chunk_completed
        cmp     al, 08h                                 ; ILLEGAL REQUEST:
        jne     read_chunk_failed                       ; no WRITE AND
        cmp     byte ptr [rw_opcode], 2Eh               ; VERIFY, write
        jne     read_chunk_failed
        mov     byte ptr [rw_opcode], 2Ah
        mov     byte ptr [rw_verify_after_write], 1
        pop     dx
        pop     ax
        pop     bx
        pop     es
        jmp     read_chunk
read_chunk_failed:
        add     sp, 4                           ; discard LBA; preserve AL error
        stc
        jmp     short read_chunk_ok
read_chunk_completed:
        cmp     byte ptr [rw_verify_after_write], 0
        je      read_chunk_verified
        ; Restore the original chunk LBA for separate VERIFY. Do not advance
        ; the data buffer or report successful WRITE WITH VERIFY before it.
        pop     dx
        pop     ax
        push    ax
        push    dx
        mov     byte ptr [xfer_opcode], 2Fh
        call    xfer_sectors
        jc      read_chunk_failed
read_chunk_verified:
        pop     dx
        pop     ax
read_chunk_ok:
        pop     bx
        pop     es
        jc      read_error
        sub     si, cx
        add     ax, cx
        adc     dx, 0
        push    ax
        push    cx
        push    dx
        call    sector_bytes                    ; < 64 KB: chunk_limit
        mov     cl, 4
        shr     ax, cl                          ; paragraphs
        add     word ptr [xfer_buffer+2], ax
        pop     dx
        pop     cx
        pop     ax
        jmp     read_loop
read_done:
        clc
        ret
read_error:
        mov     word ptr es:[bx+RH_COUNT], 0
        stc
        ret
rw_request endp

; busy bit: not removable
removable_request proc near
        mov     di, word ptr [unit_ptr]
        test    byte ptr [di+U_FLAGS], UF_REMOVABLE
        jnz     removable_yes
        mov     word ptr es:[bx+RH_STATUS], ST_BUSY or ST_DONE
        pop     ax                              ; return address
        jmp     request_done
removable_yes:
        clc
        ret
removable_request endp

; Only advertise executable operations, independent of media presence.
; Extended calls require FAT32-capable DOS. Software access flags do not
; imply hardware protection; media controls are removable-unit operations.
ioctl_query proc near
        cmp     byte ptr es:[bx+RH_LENGTH], 0Fh
        jae     ioctl_query_header
        jmp     ioctl_unsupported
ioctl_query_header:
ifdef FDD_DRIVER
        cmp     byte ptr es:[bx+RH_IOCTL_CATEGORY], 80h
        jne     ioctl_query_standard
        cmp     byte ptr es:[bx+RH_IOCTL_MINOR], 5
        ja      ioctl_query_bad
        mov     di, word ptr [unit_ptr]
        test    byte ptr [di+U_FLAGS], UF_REMOVABLE
        jz      ioctl_query_bad
        clc
        ret
ioctl_query_standard:
endif
        mov     ah, byte ptr es:[bx+RH_IOCTL_CATEGORY]
        mov     al, byte ptr es:[bx+RH_IOCTL_MINOR]
        cmp     ah, 08h
        je      ioctl_query_codes
        cmp     ah, 48h
        jne     ioctl_query_edr
        cmp     byte ptr [fat32_enabled], 0
        jne     ioctl_query_codes
ioctl_query_bad:
        jmp     ioctl_unsupported
; This is an alternate QUERY-only envelope, not an alternate data-operation
; packet. Require its exact command/header shape before reading category/minor
; from RH_COUNT. On a supported query zero that count as required by this ABI;
; do not route SET/track/raw operations through guessed EDR field offsets.
ioctl_query_edr:
        ; EDR-DOS QUERY alone puts category/minor in its legacy byte count.
        cmp     byte ptr es:[bx+RH_COMMAND], CMD_IOCTL_QUERY
        jne     ioctl_query_bad
        cmp     byte ptr es:[bx+RH_LENGTH], 16h
        jne     ioctl_query_bad
        cmp     byte ptr es:[bx+RH_MEDIA], 0
        jne     ioctl_query_bad
        mov     ax, word ptr es:[bx+RH_COUNT]
        cmp     ah, 08h
        jne     ioctl_query_bad
        call    ioctl_query_codes
        jc      ioctl_query_return
        mov     word ptr es:[bx+RH_COUNT], 0
ioctl_query_return:
        ret
ioctl_query endp

; One registry for both standard categories and the EDR-DOS query envelope.
; AL=minor, AH=category; only category 08h offers removable-media controls.
; Capability discovery must agree with generic_ioctl's dispatch. Recognizing
; a DOS function number does not mean the attached hardware supports every
; optional CDB; report the driver's implemented contract and qualify removable
; or FAT32-only functions separately.
ioctl_query_codes proc near
        push    si
        mov     si, offset ioctl_block_minors
ioctl_query_scan:
        cmp     byte ptr [si], 0FFh
        je      ioctl_query_media
        cmp     al, byte ptr [si]
        je      ioctl_query_known
        inc     si
        jmp     short ioctl_query_scan
ioctl_query_media:
        cmp     ah, 08h
        jne     ioctl_query_unknown
ifdef FDD_DRIVER
        cmp     al, 42h                         ; format, media type
        je      ioctl_query_known
        cmp     al, 68h
        je      ioctl_query_known
endif
        cmp     al, 48h
        je      ioctl_query_media_known
        cmp     al, 49h
        jne     ioctl_query_unknown
ioctl_query_media_known:
        mov     di, word ptr [unit_ptr]
        test    byte ptr [di+U_FLAGS], UF_REMOVABLE
        jz      ioctl_query_unknown
ioctl_query_known:
        pop     si
        clc
        ret
ioctl_query_unknown:
        pop     si
        mov     al, ERR_UNKNOWN_CMD
        stc
        ret
ioctl_query_codes endp
ioctl_block_minors db 40h,41h,46h,47h,60h,61h,62h,66h,67h,0FFh

ioctl_unsupported:
        mov     al, ERR_UNKNOWN_CMD
        stc
        ret

; Generic block IOCTL dispatcher: query capability before accessing the
; function-specific packet. Category 80h belongs to ASPIFDD's RAW1 binding;
; standard categories dispatch to parameter, track, access, media or ID handlers.
generic_ioctl proc near
        call    ioctl_query
        jc      ioctl_unsupported
        cmp     byte ptr es:[bx+RH_LENGTH], 17h
        jb      ioctl_unsupported
ifdef FDD_DRIVER
        cmp     byte ptr es:[bx+RH_IOCTL_CATEGORY], 80h
        jne     ioctl_standard
        jmp     raw_ioctl
ioctl_standard:
endif
        cmp     byte ptr es:[bx+RH_IOCTL_MINOR], 40h
        jne     ioctl_not_set_parameters
        jmp     set_parameters
ioctl_not_set_parameters:
        mov     al, byte ptr es:[bx+RH_IOCTL_MINOR]
ifdef FDD_DRIVER
        cmp     al, 42h
        jne     ioctl_not_format
        jmp     ioctl_format
ioctl_not_format:
        cmp     al, 68h
        jne     ioctl_not_media_type
        jmp     ioctl_media_type
ioctl_not_media_type:
endif
        cmp     al, 41h
        je      ioctl_track_dispatch
        cmp     al, 61h
        je      ioctl_track_dispatch
        cmp     al, 62h
        jne     ioctl_not_track
ioctl_track_dispatch:
        jmp     ioctl_track
ioctl_not_track:
        cmp     al, 47h
        je      ioctl_access_dispatch
        cmp     al, 67h
        jne     ioctl_not_access
ioctl_access_dispatch:
        jmp     ioctl_access_flag
ioctl_not_access:
        cmp     byte ptr es:[bx+RH_IOCTL_MINOR], 48h
        jne     ioctl_not_lock
        jmp     ioctl_media_lock
ioctl_not_lock:
        cmp     byte ptr es:[bx+RH_IOCTL_MINOR], 49h
        jne     ioctl_not_eject
        jmp     ioctl_media_eject
ioctl_not_eject:
        cmp     byte ptr es:[bx+RH_IOCTL_MINOR], 46h
        jne     ioctl_not_set_id
        jmp     set_media_id
ioctl_not_set_id:
        cmp     byte ptr es:[bx+RH_IOCTL_MINOR], 66h
        jne     ioctl_get_parameters
        jmp     get_media_id
; Category 08h, minor 60h: seven descriptor bytes + the 25-byte DOS BPB.
; Bit 0 selects current media instead of installation-time defaults. Bit 2
; (uniform sector sizes) is accepted; reserved/track-layout-only bits fail.
; Never modify the output until all input/media/geometry checks succeed.
ioctl_get_parameters:
        les     bp, dword ptr es:[bx+RH_IOCTL_PARAM]
        mov     word ptr [ioctl_bpb_size], BPB_SIZE
        mov     ax, 0FFE0h
        les     bx, [request_ptr]
        cmp     byte ptr es:[bx+RH_IOCTL_CATEGORY], 48h
        jne     ioctl_parameter_size
        mov     word ptr [ioctl_bpb_size], BPB_STORE_SIZE
        mov     ax, 0FFC4h
ioctl_parameter_size:
        les     bp, dword ptr es:[bx+RH_IOCTL_PARAM]
        cmp     bp, ax
        ja      ioctl_bad_parameter
        mov     ax, es
        or      ax, bp
        jz      ioctl_bad_parameter             ; never write through NULL
        mov     al, es:[bp]
        test    al, 0FAh
        jz      ioctl_parameter_valid
ioctl_bad_parameter:
        jmp     ioctl_unsupported
ioctl_parameter_valid:
        push    es
        push    bp
        mov     di, word ptr [unit_ptr]
        test    al, 1
        jnz     ioctl_current
        lea     si, [di+U_DEFAULT_BPB]
        jmp     short ioctl_bpb_ready
ioctl_current:
        test    byte ptr [di+U_FLAGS], UF_BPB_OVERRIDE
        jnz     ioctl_current_cached
        test    byte ptr [di+U_FLAGS], UF_REMOVABLE
        jz      ioctl_current_cached
        call    load_volume                     ; read only, refresh partition/BPB
        jnc     ioctl_current_cached
        jmp     ioctl_media_failed
ioctl_current_cached:
        test    byte ptr [di+U_FLAGS], UF_MEDIA
        jnz     ioctl_current_present
        jmp     ioctl_no_medium
ioctl_current_present:
        lea     si, [di+U_BPB]
ioctl_bpb_ready:
        cmp     word ptr [si+BPB_FATSIZE], 0
        jne     ioctl_fat_size_ok
        cmp     word ptr [ioctl_bpb_size], BPB_STORE_SIZE
        je      ioctl_fat_size_ok
        jmp     ioctl_no_medium
ioctl_fat_size_ok:
        pop     bp
        pop     es
        ; Logical geometry, rounded up; never divide by zero or overflow.
        mov     ax, word ptr [si+BPB_HEADS]
        mul     word ptr [si+BPB_SPT]
        or      dx, dx
        jnz     ioctl_bad_geometry
        or      ax, ax
        jz      ioctl_bad_geometry
        mov     cx, ax
        xor     dx, dx
        mov     ax, word ptr [si+BPB_TOTAL16]
        or      ax, ax
        jnz     ioctl_total_ready
        mov     ax, word ptr [si+BPB_TOTAL32]
        mov     dx, word ptr [si+BPB_TOTAL32+2]
ioctl_total_ready:
        mov     bx, ax
        or      bx, dx
        jz      ioctl_bad_geometry
        add     ax, word ptr [si+BPB_HIDDEN]
        adc     dx, word ptr [si+BPB_HIDDEN+2]
        jc      ioctl_bad_geometry
        cmp     dx, cx
        jae     ioctl_bad_geometry
        div     cx
        or      dx, dx
        jz      ioctl_cylinders_ready
        inc     ax
        jz      ioctl_bad_geometry
ioctl_cylinders_ready:
        mov     word ptr es:[bp+4], ax
        mov     byte ptr es:[bp+1], 7            ; other removable block device
        mov     word ptr es:[bp+2], 0           ; no hardware lock claim
        test    byte ptr [di+U_FLAGS], UF_REMOVABLE
        jnz     ioctl_attributes_ready
        mov     byte ptr es:[bp+1], 5            ; fixed disk
        mov     word ptr es:[bp+2], 1
ioctl_attributes_ready:
        mov     byte ptr es:[bp+6], 0
        lea     di, [bp+7]
        mov     cx, word ptr [ioctl_bpb_size]
        rep     movsb
        clc
        ret
ioctl_no_medium:
        mov     al, ERR_NOT_READY
ioctl_media_failed:
        pop     bp
        pop     es
        stc
        ret
ioctl_bad_geometry:
        mov     al, ERR_UNKNOWN_MEDIA
        stc
        ret
generic_ioctl endp

        include common/dos/block_params.inc
        include common/dos/block_track.inc
ifdef FDD_DRIVER
        include common/dos/block_format.inc
endif

; 08h/66h: info level 0, serial (4), volume label (11), filesystem text (8).
; Always load this unit's actual boot sector, including partition selection:
; sector_buf may belong to another unit or a previous medium. No writes.
; Media-ID describes filesystem boot metadata. Load a valid volume and check
; the extended signature before copying serial/label/type bytes. It is unrelated
; to INQUIRY identity, device capacity or a unique hardware serial number.
get_media_id proc near
        les     bp, dword ptr es:[bx+RH_IOCTL_PARAM]
        cmp     bp, 0FFE7h                      ; 25-byte packet
        ja      media_id_invalid
        mov     ax, es
        or      ax, bp
        jz      media_id_invalid
        cmp     word ptr es:[bp], 0
        jne     media_id_invalid
        push    es
        push    bp
        mov     di, word ptr [unit_ptr]
        call    load_volume
        jc      media_id_failed
        mov     si, offset sector_buf+26h
        test    byte ptr [di+U_FLAGS], UF_FAT32
        jz      media_id_signature
        mov     si, offset sector_buf+42h
media_id_signature:
        cmp     byte ptr [si], 29h
        jne     media_id_unavailable
        pop     bp
        pop     es
        inc     si
        lea     di, [bp+2]
        mov     cx, 23
        rep     movsb
        clc
        ret
media_id_unavailable:
        mov     al, ERR_UNKNOWN_MEDIA
media_id_failed:
        pop     bp
        pop     es
        stc
        ret
media_id_invalid:
        jmp     ioctl_unsupported
get_media_id endp

; SET Media-ID: copy only the 23 metadata bytes, never geometry/boot code.
; Preflight FAT32 backup layout, then update/verify backup before primary.
; No retries or success-only masking of partial/failed writes.
; Filesystem metadata update, not raw serial-number assignment. Preserve the
; boot sector's other fields and validate the FAT layout before writing. FAT32
; backup metadata and failure reporting are part of the same request policy.
set_media_id proc near
        les     bp, dword ptr es:[bx+RH_IOCTL_PARAM]
        cmp     bp, 0FFE7h
        jbe     set_id_pointer
        jmp     ioctl_unsupported
set_id_pointer:
        mov     ax, es
        or      ax, bp
        jnz     set_id_not_null
        jmp     set_id_invalid
set_id_not_null:
        cmp     word ptr es:[bp], 0
        je      set_id_level_ok
        jmp     set_id_invalid
set_id_level_ok:
        ; Capture input before disk I/O; caller's packet is never modified.
        push    ds
        push    es
        pop     ds
        push    cs
        pop     es
        lea     si, [bp+2]
        mov     di, offset media_id_value
        mov     cx, 23
        rep     movsb
        pop     ds
        mov     di, word ptr [unit_ptr]
        call    load_volume
        jnc     set_id_volume_ready
        jmp     set_id_failed
set_id_volume_ready:
        mov     word ptr [media_id_offset], 27h
        mov     word ptr [media_id_backup], 0
        mov     word ptr [media_id_backup+2], 0
        test    byte ptr [di+U_FLAGS], UF_FAT32
        jz      set_id_signature
        mov     word ptr [media_id_offset], 43h
        mov     ax, word ptr [sector_buf+50]
        or      ax, ax
        jz      set_id_signature
        cmp     ax, 0FFFFh
        je      set_id_signature
        xor     dx, dx
        add     ax, word ptr [di+U_START]
        adc     dx, word ptr [di+U_START+2]
        jnc     set_id_backup_lba
        jmp     set_id_media_bad
set_id_backup_lba:
        mov     word ptr [media_id_backup], ax
        mov     word ptr [media_id_backup+2], dx
set_id_signature:
        mov     si, word ptr [media_id_offset]
        cmp     byte ptr [sector_buf+si-1], 29h
        jne     set_id_media_bad
        push    cs
        pop     es
        call    unit_bytes
        mov     cx, ax
        mov     si, offset sector_buf
        mov     di, word ptr [media_id_primary]
        rep     movsb
        mov     ax, word ptr [media_id_backup]
        mov     dx, word ptr [media_id_backup+2]
        mov     cx, ax
        or      cx, dx
        jz      set_id_primary
        mov     cx, 1
        call    read_sectors
        jc      set_id_failed
        cmp     word ptr [sector_buf+510], 0AA55h
        jne     set_id_media_bad
        cmp     byte ptr [sector_buf+42h], 29h
        jne     set_id_media_bad
        mov     si, offset sector_buf+0Bh
        mov     di, word ptr [media_id_primary]
        add     di, 0Bh
        mov     cx, BPB_STORE_SIZE
        repe    cmpsb
        jne     set_id_media_bad
        mov     ax, word ptr [media_id_backup]
        mov     dx, word ptr [media_id_backup+2]
        call    write_media_id_sector
        jc      set_id_failed
set_id_primary:
        mov     di, word ptr [unit_ptr]
        call    unit_bytes
        mov     cx, ax
        mov     si, word ptr [media_id_primary]
        mov     di, offset sector_buf
        rep     movsb
        mov     di, word ptr [unit_ptr]
        mov     ax, word ptr [di+U_START]
        mov     dx, word ptr [di+U_START+2]
        call    write_media_id_sector
        jc      set_id_failed
        clc
        ret
set_id_invalid:
        jmp     ioctl_unsupported
set_id_media_bad:
        mov     al, ERR_UNKNOWN_MEDIA
set_id_failed:
        mov     di, word ptr [unit_ptr]
        and     byte ptr [di+U_FLAGS], not (UF_MEDIA or UF_BPB_OVERRIDE)
        stc
        ret
set_media_id endp

; DX:AX is one previously validated physical boot-sector LBA. ES=CS.
write_media_id_sector proc near
        mov     word ptr [media_id_target], ax
        mov     word ptr [media_id_target+2], dx
        mov     si, offset media_id_value
        mov     di, offset sector_buf
        add     di, word ptr [media_id_offset]
        mov     cx, 23
        rep     movsb
        mov     word ptr [xfer_buffer], offset sector_buf
        mov     word ptr [xfer_buffer+2], cs
        mov     byte ptr [xfer_opcode], 2Ah
        mov     cx, 1
        call    xfer_sectors
        jc      write_id_done
        mov     ax, word ptr [media_id_verify]
        mov     word ptr [xfer_buffer], ax
        mov     word ptr [xfer_buffer+2], cs
        mov     ax, word ptr [media_id_target]
        mov     dx, word ptr [media_id_target+2]
        mov     cx, 1
        call    read_sectors
        jc      write_id_done
        mov     di, word ptr [unit_ptr]
        call    unit_bytes
        mov     cx, ax
        mov     si, offset sector_buf
        mov     di, word ptr [media_id_verify]
        repe    cmpsb
        je      write_id_ok
        mov     al, ERR_WRITE
        stc
        ret
write_id_ok:
        clc
write_id_done:
        ret
write_media_id_sector endp

; 08h/48h:47h and 67h, two-byte packet: reserved=0, access byte.
; Any nonzero SET value enables normal DOS block reads/writes; GET returns
; a canonical 0/1. This is per-unit software policy, independent of medium,
; hardware write protection and PREVENT/ALLOW counts. Administrative/raw
; access is separate so a formatter can disable filesystem block traffic.
ioctl_access_flag proc near
        mov     dl, byte ptr es:[bx+RH_IOCTL_MINOR]
        les     bp, dword ptr es:[bx+RH_IOCTL_PARAM]
        cmp     bp, 0FFFEh
        ja      access_bad_packet
        mov     ax, es
        or      ax, bp
        jz      access_bad_packet
        cmp     byte ptr es:[bp], 0
        jne     access_bad_packet
        mov     di, word ptr [unit_ptr]
        cmp     dl, 67h
        je      access_get
        cmp     byte ptr es:[bp+1], 0
        je      access_disable
        and     byte ptr [di+U_FLAGS], not UF_NOACCESS
        clc
        ret
access_disable:
        or      byte ptr [di+U_FLAGS], UF_NOACCESS
        clc
        ret
access_get:
        mov     al, 1
        test    byte ptr [di+U_FLAGS], UF_NOACCESS
        jz      access_result
        xor     al, al
access_result:
        mov     byte ptr es:[bp+1], al
        clc
        ret
access_bad_packet:
        jmp     ioctl_unsupported
ioctl_access_flag endp

; DOS 08h/48h: byte operation 0=lock, 1=unlock, 2=status; byte result count.
; Never mutate count/output on a rejected request or failed hardware command.
; Nested DOS locks translate to hardware only at the edges: 0->1 PREVENT,
; 1->0 ALLOW. Intermediate count changes stay in software. Overflow, unmatched
; unlock and failed hardware commands must not publish a new lock count.
ioctl_media_lock proc near
        les     bp, dword ptr es:[bx+RH_IOCTL_PARAM]
        cmp     bp, 0FFFEh
        ja      media_lock_bad_packet
        mov     ax, es
        or      ax, bp
        jz      media_lock_bad_packet
        mov     al, byte ptr es:[bp]
        cmp     al, 2
        ja      media_lock_bad_packet
        mov     di, word ptr [unit_ptr]
        je      media_lock_result
        or      al, al
        jnz     media_unlock
        cmp     byte ptr [di+U_LOCKS], 0FFh
        je      media_lock_bad_count
        cmp     byte ptr [di+U_LOCKS], 0
        jne     media_lock_increment
        call    sibling_locks                 ; another volume holds the device
        or      ax, ax
        jnz     media_lock_increment
        mov     ax, 011Eh                     ; PREVENT, first accepted lock
        call    medium_control_result
        jc      media_lock_done
media_lock_increment:
        inc     byte ptr [di+U_LOCKS]
        jmp     short media_lock_result
media_unlock:
        cmp     byte ptr [di+U_LOCKS], 0
        je      media_lock_bad_count
        cmp     byte ptr [di+U_LOCKS], 1
        jne     media_lock_decrement
        call    sibling_locks
        or      ax, ax
        jnz     media_lock_decrement
        mov     ax, 001Eh                     ; ALLOW, final accepted unlock
        call    medium_control_result
        jc      media_lock_done
media_lock_decrement:
        dec     byte ptr [di+U_LOCKS]
media_lock_result:
        mov     al, byte ptr [di+U_LOCKS]
        mov     byte ptr es:[bp+1], al
        clc
media_lock_done:
        ret
media_lock_bad_count::
        mov     al, ERR_GENERAL
        stc
        ret
media_lock_bad_packet:
        jmp     ioctl_unsupported
ioctl_media_lock endp

; DOS 08h/49h: eject removable medium. No parameter block is required.
ioctl_media_eject proc near
        mov     di, word ptr [unit_ptr]
        cmp     byte ptr [di+U_LOCKS], 0
        jne     media_lock_bad_count
        call    sibling_locks                 ; locked through another volume
        or      ax, ax
        jnz     media_lock_bad_count
        mov     ax, 021Bh                     ; LoEj=1, Start=0
        call    medium_control_result
        jc      media_eject_done
        and     byte ptr [di+U_FLAGS], not (UF_MEDIA or UF_BPB_OVERRIDE)
        call    siblings_changed
media_eject_done:
        ret
ioctl_media_eject endp

; Convert shared no-data CDB completion into this block driver's CF/AL.
; An unsupported PREVENT/ALLOW must not count as a lock; callers commit lock or
; media state only on clear carry. DATA PROTECT can legitimately be AL=0 on an
; error path, so carry remains authoritative.
medium_control_result proc near
        call    aspi_media_control
        call    aspi_result
        jnc     medium_control_done
        cmp     al, 5                         ; unsupported PREVENT is not a lock
        jne     medium_control_error
        mov     al, ERR_UNKNOWN_CMD
        stc
        ret
medium_control_error:
        call    sense_to_doserr
        stc
medium_control_done:
        ret
medium_control_result endp

        include common/aspi/aspi_client.inc
        include common/aspi/media_control.inc
ifdef FDD_DRIVER
        include common/dos/raw_media.inc
endif
        include common/dos/exfat_svc.inc
ifndef FDD_DRIVER
        include common/dos/int13.inc
endif
; Resident placeholder: also needed after runtime blank-media exchanges, and
; the BPB of exFAT units.
default_bpb     dw      512
                db      1
                dw      1
                db      2
                dw      224
                dw      2880
                db      0F0h
                dw      9,18,2
                dd      0,0
                db      BPB_STORE_SIZE-BPB_SIZE dup (0)

; INIT: the largest sector size for DOS's buffers, when no unit's BPB has it
; (/SEC:n for media inserted later); default_bpb scaled to it
big_bpb         db      BPB_STORE_SIZE dup (0)

caller_ss       dw      0
caller_sp       dw      0
driver_stack    db      768 dup (0)
driver_stack_top label byte

; Three sector buffers, last: sector_buf, then the Media-ID primary and verify
; copies. INIT uses room for the largest sectors; what stays resident is three
; of sec_shift_max (init_installed), so 512-byte setups do not pay for it.
sector_buf      db      3 * (512 shl MAX_SHIFT) dup (0)

resident_end label byte

;=============================================================================
; initialization (discarded after INIT)
;=============================================================================

        include common/aspi/aspi_init.inc
        include common/aspi/aspi_print.inc

; INQUIRY vendor/product substrings of removable-media drives for ASPIFDD
        include common/aspi/removable.inc
ifndef FDD_DRIVER
        include common/dos/int13_init.inc
endif

first_drive     db      0
dev_units       db      0               ; units of the device being added

; Options (CONFIG.SYS line), as ASPIDISK has them:
;   /ID:[h:]t[,[h:]t...]  only these targets (h = host adapter, else any)
;   /NOSPINUP             do not start stopped drives
;   /PAUSE                wait for a key after the messages
;   /R:n                  ASPIDSK: letters for each removable device, at
;                         least n (1..8, default 1); an empty reader gets one
;   /SEC:n                sectors of up to n bytes (512, 1024, 2048) for media
;                         inserted later; DOS's buffers grow to n (not on
;                         FreeDOS, whose kernel keeps 512-byte buffers)
opt_nospinup    db      0
opt_pause       db      0
opt_reserve     db      1
opt_sec         db      0               ; /SEC:n given
opt_i13         db      0               ; ASPIDSK /I13: INT 13h drives
ID_MAX          equ     8
id_count        db      0
id_list         dw      ID_MAX dup (0)  ; low byte target, high byte HA or 0FFh
opt_word        db      10 dup (0)
kw_nospinup     db      'NOSPINUP', 0
kw_pause        db      'PAUSE', 0
kw_id           db      'ID', 0
kw_r            db      'R', 0
kw_sec          db      'SEC', 0
kw_i13          db      'I13', 0
msg_pause       db      'Press any key to continue . . .', 13, 10, '$'
msg_bad_option  db      '  Unknown option ignored', 13, 10, '$'

; DOS sizes its sector buffers by the largest bytes-per-sector of the BPBs
; drivers hand over at INIT. If no unit's BPB has sec_shift_max (/SEC:n, or
; a larger medium gone again), the first removable unit hands over big_bpb
; instead and is marked changed, so its first MEDIA CHECK asks for a BPB.
; Without a removable unit nothing can grow, and sec_shift_max drops to what
; the units have. Then the Media-ID buffers follow sector_buf. -> AX = the
; end of the resident part.
init_sector_size proc near
        push    bx
        push    cx
        push    si
        push    di
        mov     cl, byte ptr [sec_shift_max]
        mov     ax, 512
        shl     ax, cl
        mov     dx, ax                          ; bytes DOS needs to learn
        xor     bx, bx                          ; largest handed over
        mov     di, offset unit_table
        xor     si, si
iss_scan:
        mov     ax, si
        cmp     al, byte ptr [unit_count]
        jae     iss_scanned
        shl     si, 1
        push    di
        mov     di, word ptr [bpb_pointers+si]
        mov     ax, word ptr [di+BPB_BYTES]
        pop     di
        shr     si, 1
        cmp     ax, bx
        jbe     iss_scan_next
        mov     bx, ax
iss_scan_next:
        inc     si
        jmp     short iss_scan
iss_scanned:
        cmp     bx, dx
        jae     iss_sized
        ; a removable unit to hand over big_bpb
        mov     di, offset unit_table
        xor     si, si
iss_removable:
        mov     ax, si
        cmp     al, byte ptr [unit_count]
        jae     iss_shrink
        test    byte ptr [di+U_FLAGS], UF_REMOVABLE
        jnz     iss_big
        add     di, UNIT_SIZE
        inc     si
        jmp     short iss_removable
iss_shrink:
        xor     cl, cl                          ; 512 shl CL >= BX
iss_shrink_next:
        mov     ax, 512
        shl     ax, cl
        cmp     ax, bx
        jae     iss_shrunk
        inc     cl
        jmp     short iss_shrink_next
iss_shrunk:
        mov     byte ptr [sec_shift_max], cl
        jmp     short iss_sized
iss_big:
        or      byte ptr [di+U_XFLAGS], XF_CHANGED
        shl     si, 1
        mov     word ptr [bpb_pointers+si], offset big_bpb
        push    es
        push    cs
        pop     es
        push    di
        mov     si, offset default_bpb
        mov     di, offset big_bpb
        mov     cx, BPB_STORE_SIZE
        rep     movsb
        pop     di
        pop     es
        ; default_bpb (1.44 MB, 512-byte sectors) in sectors of DX bytes
        mov     word ptr [big_bpb+BPB_BYTES], dx
        mov     cl, byte ptr [sec_shift_max]
        shr     word ptr [big_bpb+BPB_TOTAL16], cl
        mov     ax, 1
        shl     ax, cl
        dec     ax
        add     ax, word ptr [big_bpb+BPB_FATSIZE]
        shr     ax, cl
        mov     word ptr [big_bpb+BPB_FATSIZE], ax
iss_sized:
        mov     cl, byte ptr [sec_shift_max]
        mov     ax, 512
        shl     ax, cl
        mov     bx, offset sector_buf
        add     bx, ax
        mov     word ptr [media_id_primary], bx
        add     bx, ax
        mov     word ptr [media_id_verify], bx
        add     bx, ax
        mov     ax, bx
        pop     di
        pop     si
        pop     cx
        pop     bx
        ret
init_sector_size endp

; decimal number at DS:SI -> AX; CF if none or above 65535
po_word proc near
        push    bx
        push    cx
        push    dx
        xor     bx, bx
        mov     cx, 0FFFFh                      ; no digit yet
po_word_next:
        mov     al, byte ptr [si]
        sub     al, '0'
        jb      po_word_end
        cmp     al, 9
        ja      po_word_end
        inc     si
        xor     cx, cx
        xor     ah, ah
        push    ax
        mov     ax, 10
        mul     bx
        pop     bx
        jc      po_word_bad
        add     ax, bx
        jc      po_word_bad
        mov     bx, ax
        jmp     short po_word_next
po_word_end:
        cmp     cx, 0FFFFh
        je      po_word_bad
        mov     ax, bx
        pop     dx
        pop     cx
        pop     bx
        clc
        ret
po_word_bad:
        pop     dx
        pop     cx
        pop     bx
        stc
        ret
po_word endp

; Parse the CONFIG.SYS line after the driver path. Unknown options are
; reported and ignored.
parse_options proc near
        push    ds
        push    es
        les     bx, [request_ptr]
        lds     si, dword ptr es:[bx+RH_INIT_ARGS]
        push    cs
        pop     es
        mov     ax, ds
        or      ax, si
        jnz     po_path
        jmp     po_done                         ; no line
po_path:
        call    po_char
        jbe     po_end                          ; end of the line
        cmp     al, ' '
        je      po_next
        cmp     al, 9
        jne     po_path
po_next:
        call    po_char
        ja      po_more
po_end:
        jmp     po_done
po_more:
        cmp     al, '/'
        je      po_switch
        cmp     al, '-'
        jne     po_next
po_switch:
        ; the option's name, upper case, into opt_word
        mov     di, offset opt_word
        mov     cx, 9
po_name:
        mov     al, byte ptr [si]
        cmp     al, 'a'
        jb      po_upper
        cmp     al, 'z'
        ja      po_upper
        sub     al, 20h
po_upper:
        cmp     al, '0'                         ; digits too (/I13)
        jb      po_name_end
        cmp     al, '9'
        jbe     po_name_char
        cmp     al, 'A'
        jb      po_name_end
        cmp     al, 'Z'
        ja      po_name_end
po_name_char:
        stosb
        inc     si
        loop    po_name
po_name_end:
        mov     byte ptr es:[di], 0
        mov     di, offset kw_nospinup
        call    po_is
        jne     po_not_nospinup
        mov     byte ptr cs:[opt_nospinup], 1
        jmp     po_next
po_not_nospinup:
        mov     di, offset kw_pause
        call    po_is
        jne     po_not_pause
        mov     byte ptr cs:[opt_pause], 1
        jmp     po_next
po_not_pause:
        mov     di, offset kw_r
        call    po_is
        jne     po_not_r
        call    po_value
        jc      po_bad_near
        call    po_number
        jc      po_bad_near
        or      al, al
        jz      po_bad_near
        cmp     al, 8
        ja      po_bad_near
        mov     byte ptr cs:[opt_reserve], al
        jmp     po_next
po_bad_near:
        jmp     po_bad
po_not_r:
        mov     di, offset kw_sec
        call    po_is
        jne     po_not_sec
        call    po_value
        jc      po_bad_near
        call    po_word
        jc      po_bad_near
        xor     cl, cl
po_sec_size:
        mov     dx, 512
        shl     dx, cl
        cmp     ax, dx
        je      po_sec_ok
        inc     cl
        cmp     cl, MAX_SHIFT
        jbe     po_sec_size
        jmp     po_bad
po_sec_ok:
        mov     byte ptr cs:[sec_shift_max], cl
        mov     byte ptr cs:[opt_sec], 1
        jmp     po_next
po_not_sec:
        mov     di, offset kw_i13
        call    po_is
        jne     po_not_i13
        mov     byte ptr cs:[opt_i13], 1
        jmp     po_next
po_not_i13:
        mov     di, offset kw_id
        call    po_is
        jne     po_bad
        call    po_value
        jc      po_bad
po_id_entry:
        call    po_number                       ; [h:]t
        jc      po_bad
        mov     ah, 0FFh
        cmp     byte ptr [si], ':'
        jne     po_id_store
        inc     si
        mov     ah, al
        call    po_number
        jc      po_bad
po_id_store:                                    ; AL = target, AH = HA
        mov     bl, byte ptr cs:[id_count]
        cmp     bl, ID_MAX
        jae     po_id_more
        xor     bh, bh
        shl     bx, 1
        mov     word ptr cs:[id_list+bx], ax
        inc     byte ptr cs:[id_count]
po_id_more:
        cmp     byte ptr [si], ','
        je      po_id_comma
        jmp     po_next
po_id_comma:
        inc     si
        jmp     po_id_entry
po_bad:
        mov     dx, offset msg_bad_option
        push    ds
        push    cs
        pop     ds
        mov     ah, 09h
        int     21h
        pop     ds
        jmp     po_next
po_done:
        pop     es
        pop     ds
        ret
parse_options endp

; next character of the line -> AL; CF/ZF (jbe) at its end
po_char proc near
        lodsb
        cmp     al, 0Dh
        je      po_char_end
        cmp     al, 0Ah
        je      po_char_end
        or      al, al
        jz      po_char_end
        cmp     al, 0                           ; neither CF nor ZF
        ret
po_char_end:
        cmp     al, al                          ; ZF
        ret
po_char endp

; opt_word = the keyword at CS:DI? ZF
po_is proc near
        push    si
        mov     si, offset opt_word
po_is_next:
        mov     al, byte ptr cs:[si]
        cmp     al, byte ptr cs:[di]
        jne     po_is_done
        inc     si
        inc     di
        or      al, al
        jnz     po_is_next
po_is_done:
        pop     si
        ret
po_is endp

; ':' or '=' before a value; CF if missing
po_value proc near
        cmp     byte ptr [si], ':'
        je      po_value_ok
        cmp     byte ptr [si], '='
        je      po_value_ok
        stc
        ret
po_value_ok:
        inc     si
        clc
        ret
po_value endp

; decimal number at DS:SI -> AL (0..255); CF if none
po_number proc near
        push    bx
        xor     bx, bx
        mov     ah, 0FFh                        ; no digit yet
po_number_next:
        mov     al, byte ptr [si]
        sub     al, '0'
        jb      po_number_end
        cmp     al, 9
        ja      po_number_end
        inc     si
        xor     ah, ah
        push    ax
        mov     al, 10
        mul     bl
        pop     bx
        push    bx
        xor     bh, bh
        add     ax, bx
        pop     bx
        mov     bl, al
        or      ah, ah
        jnz     po_number_bad                   ; above 255
        jmp     short po_number_next
po_number_end:
        cmp     ah, 0FFh
        je      po_number_bad
        mov     al, bl
        pop     bx
        clc
        ret
po_number_bad:
        pop     bx
        stc
        ret
po_number endp

; /ID: is the device scan_ha:scan_target one of the listed ones? CF if not.
; Without /ID: every device is.
id_selected proc near
        push    bx
        push    cx
        mov     cl, byte ptr [id_count]
        xor     ch, ch
        jcxz    id_yes
        xor     bx, bx
id_next:
        mov     ax, word ptr [id_list+bx]
        cmp     al, byte ptr [scan_target]
        jne     id_skip
        cmp     ah, 0FFh
        je      id_yes
        cmp     ah, byte ptr [scan_ha]
        je      id_yes
id_skip:
        add     bx, 2
        loop    id_next
        stc
        jmp     short id_done
id_yes:
        clc
id_done:
        pop     cx
        pop     bx
        ret
id_selected endp

; A stopped drive ("not ready, initializing command required", 02/04/02,
; or 02/04 with another qualifier) is started with START STOP UNIT, unless
; /NOSPINUP. DI = unit. Errors are left to the volume load.
spin_up proc near
        cmp     byte ptr [opt_nospinup], 0
        jne     spin_up_done
        call    test_unit_ready
        jnc     spin_up_done
        call    aspi_sense
        jc      spin_up_done
        cmp     al, 2                           ; NOT READY
        jne     spin_up_done
        cmp     ah, 4                           ; LOGICAL UNIT NOT READY
        jne     spin_up_done
        mov     ax, 011Bh                       ; START STOP UNIT, Start=1
        call    aspi_media_control
        call    test_unit_ready                 ; its UNIT ATTENTION, if any
spin_up_done:
        mov     byte ptr [aspi_attention], 0
        ret
spin_up endp

; /PAUSE: wait for a key after INIT's messages
init_pause proc near
        cmp     byte ptr [opt_pause], 0
        je      init_pause_done
        mov     dx, offset msg_pause
        mov     ah, 09h
        int     21h
        mov     ah, 08h                         ; character input, no echo
        int     21h
init_pause_done:
        ret
init_pause endp

; INIT registers devices, not merely inserted media. Classify type-00 and
; type-07 (MO) candidates, check manager/DOS ownership, and allocate at most MAX_UNITS.
; ASPIFDD can register a placeholder for an empty/unrecognized drive; ASPIDSK
; requires a supported FAT volume before adding a unit. Runtime BPB refresh
; must not call this transient discovery code after DOS has reclaimed it.
init_request:
        call    detect_fat32_kernel
        les     bx, [request_ptr]
        mov     al, byte ptr es:[bx+RH_INIT_DRIVE]
        mov     byte ptr [first_drive], al
        call    parse_options
        call    detect_sector_kernel            ; larger sectors: which DOS
        mov     dx, offset msg_banner
        mov     ah, 09h
        int     21h
        call    aspi_open
        jnc     init_scan
        mov     dx, offset msg_no_manager
        jmp     init_failed
init_scan:
        call    aspi_scan_first
init_next_device:
        call    close_device                    ; the line of the last one
        call    aspi_scan_next
        jnc     init_device
        jmp     init_scan_done
init_device:
        cmp     byte ptr [scan_type], ASPI_DEV_DISK
        je      init_disk_type
        cmp     byte ptr [scan_type], ASPI_DEV_OPTICAL  ; MO: a disk too
        jne     init_next_device
init_disk_type:
        call    id_selected                     ; /ID: one of these?
        jc      init_next_device
        mov     al, byte ptr [unit_count]
        cmp     al, byte ptr [take_first]       ; taken units fill from the top
        jb      init_inquiry
        jmp     init_scan_done
init_inquiry:
        call    aspi_inquiry                    ; sets unit_ha/target/lun
        jc      init_next_device
        mov     al, byte ptr [scan_ha]          ; floppy-type by the manager?
        mov     ah, byte ptr [scan_target]
        mov     dl, byte ptr [scan_lun]
        mov     cx, word ptr [scan_ext_flags]
        call    query_fdd_class
        call    is_fdd_model
ifdef FDD_DRIVER
        jc      init_next_device
else
        jnc     init_next_device
endif
        call    check_disk_ownership
        jc      init_next_device
        mov     byte ptr [dev_units], 0
        mov     al, byte ptr [unit_count]
        mov     ah, UNIT_SIZE
        mul     ah
        add     ax, offset unit_table
        mov     di, ax
        mov     word ptr [unit_ptr], di         ; for the transfers below
        mov     byte ptr [di+U_SHIFT], 0
        mov     al, byte ptr [scan_ha]
        mov     byte ptr [di+U_HA], al
        mov     al, byte ptr [scan_target]
        mov     byte ptr [di+U_TARGET], al
        mov     al, byte ptr [scan_lun]
        mov     byte ptr [di+U_LUN], al
        mov     byte ptr [di+U_FLAGS], 0
        mov     byte ptr [di+U_LOCKS], 0
        test    byte ptr [inquiry_data+1], 80h
        jz      init_flags_ready
        mov     byte ptr [di+U_FLAGS], UF_REMOVABLE
init_flags_ready:
        mov     byte ptr [di+U_PART], 0
        mov     byte ptr [di+U_XFLAGS], 0
        cmp     byte ptr [scan_hot], 0
        je      init_xflags_ready
        mov     byte ptr [di+U_XFLAGS], XF_HOTPLUG
init_xflags_ready:
ifdef FDD_DRIVER
        call    format_profile
endif
        call    test_unit_ready                 ; clear UNIT ATTENTION
        call    spin_up
ifndef FDD_DRIVER
        call    i13_add
endif
init_try_volume:
        call    load_volume_x
        jnc     init_add_unit
ifdef FDD_DRIVER
        ; no disk in the drive: a placeholder BPB until BUILD BPB
        push    di
        push    es
        push    cs
        pop     es
        lea     di, [di+U_BPB]
        mov     si, offset default_bpb
        mov     cx, BPB_STORE_SIZE
        rep     movsb
        pop     es
        pop     di
        jmp     short init_add_unit
else
        ; ASPIDSK: an unusable volume is skipped, the next one tried;
        ; without further volumes the device is done
        cmp     byte ptr [part_missing], 0
        jne     init_device_done
        inc     byte ptr [di+U_PART]
        jmp     init_try_volume
init_device_done:
        ; /R: a removable device keeps at least that many letters, for the
        ; volumes of media inserted later; an empty reader gets one
        test    byte ptr [di+U_FLAGS], UF_REMOVABLE
        jz      init_device_next
        mov     al, byte ptr [dev_units]
        cmp     al, byte ptr [opt_reserve]
        jae     init_device_next
        push    di
        push    es
        push    cs
        pop     es
        lea     di, [di+U_BPB]
        mov     si, offset default_bpb
        mov     cx, BPB_STORE_SIZE
        rep     movsb
        pop     es
        pop     di
        jmp     short init_add_unit
init_device_next:
        jmp     init_next_device
endif
; Only accepted devices reach the DOS unit/BPB pointer arrays. Capture the
; default logical BPB separately from the current one so media changes do not
; silently redefine GET DEFAULT PARAMETERS. All published BPB pointers refer
; to resident unit-table storage, not the transient INQUIRY or sector scratch.
init_add_unit:
        ; Standard parameters remain stable when removable media change.
        push    di
        push    es
        push    cs
        pop     es
        lea     si, [di+U_BPB]
        lea     di, [di+U_DEFAULT_BPB]
        mov     cx, BPB_STORE_SIZE
        rep     movsb
        pop     es
        pop     di
ifdef FDD_DRIVER
        cmp     byte ptr [take_pending], 0
        je      init_dos_unit
        call    take_unit
        jmp     init_next_device
init_dos_unit:
endif
        mov     bl, byte ptr [unit_count]
        xor     bh, bh
        shl     bx, 1
        lea     ax, [di+U_BPB]
        mov     word ptr [bpb_pointers+bx], ax
        call    note_unit
        inc     byte ptr [unit_count]
        inc     byte ptr [dev_units]
ifndef FDD_DRIVER
        ; ASPIDSK: each volume of the device its own unit, in the next slot
        mov     al, byte ptr [unit_count]
        cmp     al, MAX_UNITS
        jae     init_device_full
        mov     si, di
        add     di, UNIT_SIZE
        mov     word ptr [unit_ptr], di
        mov     al, byte ptr [si+U_SHIFT]
        mov     byte ptr [di+U_SHIFT], al
        mov     al, byte ptr [si+U_HA]
        mov     byte ptr [di+U_HA], al
        mov     al, byte ptr [si+U_TARGET]
        mov     byte ptr [di+U_TARGET], al
        mov     al, byte ptr [si+U_LUN]
        mov     byte ptr [di+U_LUN], al
        mov     al, byte ptr [si+U_FLAGS]
        and     al, UF_REMOVABLE
        mov     byte ptr [di+U_FLAGS], al
        mov     byte ptr [di+U_LOCKS], 0
        mov     al, byte ptr [si+U_XFLAGS]
        and     al, XF_HOTPLUG
        mov     byte ptr [di+U_XFLAGS], al
        mov     al, byte ptr [si+U_PART]
        inc     al
        mov     byte ptr [di+U_PART], al
        jmp     init_try_volume
init_device_full:
endif
        jmp     init_next_device
init_scan_done:
        call    close_device
ifndef FDD_DRIVER
        call    i13_print_all
endif
ifdef FDD_DRIVER
        call    take_over_dpbs
endif
        cmp     byte ptr [unit_count], 0
        jne     init_installed
ifdef FDD_DRIVER
        ; only taken-over units: stay resident as a character device, DOS
        ; drops a block device without units
        cmp     byte ptr [take_first], MAX_UNITS
        jb      init_char_only
else
        ; only INT 13h drives (/I13, no FAT volume): the same
        cmp     byte ptr [i13_count], 0
        jne     init_char_only
endif
        mov     dx, offset msg_no_device
init_failed:
        mov     byte ptr [sec_shift_grow], 0
        mov     ah, 09h
        int     21h
        les     bx, [request_ptr]
        mov     byte ptr es:[bx+RH_INIT_UNITS], 0
        mov     word ptr es:[bx+RH_INIT_END], 0
        mov     word ptr es:[bx+RH_INIT_END+2], cs
        mov     word ptr es:[bx+RH_STATUS], ST_DONE
        call    init_pause
        jmp     request_done
init_char_only:
        mov     word ptr [driver_start+4], 8000h        ; character device
        mov     byte ptr [sec_shift_grow], 0
        call    init_sector_size
        les     bx, [request_ptr]
        mov     word ptr es:[bx+RH_INIT_END], ax
        mov     word ptr es:[bx+RH_INIT_END+2], cs
        mov     byte ptr es:[bx+RH_INIT_UNITS], 0
        mov     word ptr es:[bx+RH_STATUS], ST_DONE
ifndef FDD_DRIVER
        call    i13_install
endif
        call    init_pause
        jmp     request_done
init_installed:
        mov     byte ptr [sec_shift_grow], 0
        call    init_sector_size                ; -> AX = resident end
        les     bx, [request_ptr]
        mov     word ptr es:[bx+RH_INIT_END], ax
        mov     al, byte ptr [unit_count]
        mov     byte ptr es:[bx+RH_INIT_UNITS], al
        mov     word ptr es:[bx+RH_INIT_END+2], cs
        mov     word ptr es:[bx+RH_INIT_ARGS], offset bpb_pointers
        mov     word ptr es:[bx+RH_INIT_ARGS+2], cs
        mov     word ptr es:[bx+RH_STATUS], ST_DONE
ifndef FDD_DRIVER
        call    i13_install
endif
        call    init_pause
        jmp     request_done

; INIT-only ownership check before TUR, volume reads or DOS unit allocation.
; Int13 accessibility alone does not mean DOS has claimed the device.
; Only an explicit unsupported command permits the legacy fallback.
; Avoid exposing a second DOS unit for a disk already exposed to DOS by the
; manager/BIOS path; INT 13h mapping alone is not the same as DOS ownership.
; GET DISK INFO is manager policy, not an execute-SCSI CDB; classify its ownership
; enum as a whole value. An unsupported ownership query has its own compatibility
; path and must not be confused with a known existing INT 13h/DOS owner.
check_disk_ownership proc near
        call    is_shuttle_manager
        jne     ownership_query
        ; The same managers ignore the LUN and answer every one with LUN 0's
        ; drive, which would give one drive eight DOS units.
        cmp     byte ptr [scan_lun], 0
        je      ownership_unsupported
        stc
        ret
ownership_query:
        call    clear_srb
        mov     byte ptr [srb+SRB_Cmd], SC_GET_DISK_INFO
        mov     al, byte ptr [scan_ha]
        mov     byte ptr [srb+SRB_HaId], al
        mov     al, byte ptr [scan_target]
        mov     byte ptr [srb+SRB_Target], al
        mov     al, byte ptr [scan_lun]
        mov     byte ptr [srb+SRB_Lun], al
        ; A broken manager returning success without output is not flag 0.
        mov     byte ptr [srb+SRB_DriveFlags], 0FFh
        call    call_aspi
        cmp     byte ptr [srb+SRB_Status], SS_INVALID_CMD
        je      ownership_unsupported
        cmp     byte ptr [srb+SRB_Status], SS_COMP
        jne     ownership_failed
        mov     al, byte ptr [srb+SRB_DriveFlags]
        cmp     al, DISK_NOT_INT13
        je      ownership_available
        cmp     al, DISK_INT13
        je      ownership_available
        cmp     al, DISK_INT13_AND_DOS
        jne     ownership_failed
ifdef FDD_DRIVER
        ; a BIOS floppy drive (the LS-120 as A:): take its letter over
        mov     al, byte ptr [srb+SRB_Int13DriveInfo]
        mov     byte ptr [take_drive], al
        mov     byte ptr [take_match], 0
        call    find_take_dpb
        jc      ownership_owned
        mov     byte ptr [take_pending], 1
        clc
        ret
ownership_owned:
endif
        mov     dx, offset msg_bios_owned
        call    print_ownership_device
        stc
        ret
ownership_failed:
        mov     dx, offset msg_ownership_failed
        call    print_ownership_device
        stc
        ret
ownership_unsupported:
        cmp     byte ptr [ownership_warned], 0
        jne     ownership_available
        mov     byte ptr [ownership_warned], 1
        mov     dx, offset msg_ownership_unknown
        mov     ah, 09h
        int     21h
ownership_available:
        clc
        ret
check_disk_ownership endp

; Shuttle's managers (SD120PPD.SYS 5.46 for the parallel LS-120 at least)
; accept commands 0-6 but their handler table stops at 5: GET DISK INFO jumps
; into unrelated code and the SRB stays pending for ever, so call_aspi would
; never return. Ask only the host inquiry for scan_ha and treat such a manager
; as one without GET DISK INFO, LUN 0 only. ZF set = Shuttle. Clobbers the SRB.
is_shuttle_manager proc near
        push    si
        push    di
        push    cx
        push    es
        call    scan_ha_inquiry
        push    ds
        pop     es
        mov     si, offset shuttle_id
        mov     di, offset srb+HA_ManagerId
        mov     cx, SHUTTLE_ID_LEN
        repe    cmpsb
        je      shuttle_done
        mov     si, offset shuttle_id
        mov     di, offset srb+HA_Identifier
        mov     cx, SHUTTLE_ID_LEN
        repe    cmpsb
shuttle_done:
        pop     es
        pop     cx
        pop     di
        pop     si
        ret
is_shuttle_manager endp

shuttle_id      db      'SHUTTLE'
SHUTTLE_ID_LEN  equ     $ - shuttle_id

; DX points to the diagnostic prefix. No device commands are issued here.
print_ownership_device proc near
        call    print_ha_title
        mov     ah, 09h
        int     21h
        call    print_address
        mov     dx, offset msg_crlf
        mov     ah, 09h
        int     21h
        ret
print_ownership_device endp

ownership_warned db 0

ifdef FDD_DRIVER
take_pending    db      0
take_drive      db      0                       ; BIOS drive
take_match      db      0                       ; find_take_dpb: by take_start
take_start      dd      0
take_letter     db      MAX_UNITS dup (0)       ; per taken slot: DOS letter
msg_taken       db      ' (from BIOS)$'

; The letter DOS has BIOS drive AL as, and its DPB. A floppy drive n is
; the built-in driver's unit n, letter n; a hard disk's FAT volumes are
; named by the built-in driver's drive data tables (INT 2Fh AX=0803h), the
; one starting at take_start when take_match is set. DOS 4 or later.
; -> AL = letter (0 = A:), ES:BX = DPB; CF if there is none.
find_take_dpb proc near
        push    cx
        push    dx
        push    si
        push    di
        mov     dl, al                          ; AH=30h returns BL:CX
        mov     ah, 30h
        int     21h
        cmp     al, 4
        jb      ftd_none_far
        mov     al, dl
        mov     cl, dl
        test    al, 80h
        jnz     ftd_hard
        cmp     al, 2                           ; A: and B:
        jb      ftd_letter
ftd_none_far:
        jmp     ftd_none
ftd_hard:
        mov     ax, 0800h                       ; DRIVER.SYS support there?
        int     2Fh
        cmp     al, 0FFh
        jne     ftd_none_far
        push    ds
        mov     ax, 0803h                       ; DS:DI = first drive data table
        int     2Fh
        mov     ax, ds
        pop     ds
        mov     es, ax
        mov     bx, di
        or      ax, ax
        jz      ftd_none
ftd_ddt:
        cmp     bx, 0FFFFh
        je      ftd_none
        cmp     byte ptr es:[bx+4], cl          ; its BIOS drive
        jne     ftd_ddt_next
        cmp     byte ptr [take_match], 0
        je      ftd_ddt_found
        mov     ax, word ptr [take_start]       ; hidden sectors: the start
        cmp     word ptr es:[bx+06h+BPB_HIDDEN], ax
        jne     ftd_ddt_next
        mov     ax, word ptr [take_start+2]
        cmp     word ptr es:[bx+06h+BPB_HIDDEN+2], ax
        jne     ftd_ddt_next
ftd_ddt_found:
        mov     al, byte ptr es:[bx+5]          ; its letter
        jmp     short ftd_letter
ftd_ddt_next:
        les     bx, es:[bx]
        jmp     short ftd_ddt
ftd_letter:
        mov     cl, al
        mov     ah, 52h
        int     21h
        les     bx, es:[bx]                     ; the first DPB
ftd_next:
        cmp     bx, 0FFFFh
        je      ftd_none
        cmp     byte ptr es:[bx], cl            ; its drive
        jne     ftd_skip
        cmp     byte ptr es:[bx+1], cl          ; the built-in driver's unit
        jne     ftd_none
        mov     al, cl
        pop     di
        pop     si
        pop     dx
        pop     cx
        clc
        ret
ftd_skip:
        les     bx, es:[bx+19h]
        jmp     short ftd_next
ftd_none:
        pop     di
        pop     si
        pop     dx
        pop     cx
        stc
        ret
find_take_dpb endp

; INIT: the unit just loaded at DI goes to the top of unit_table instead of
; to DOS. Its letter is the BIOS drive's.
take_unit proc near
        mov     byte ptr [take_pending], 0
        ; the letter of the very volume this unit has
        mov     ax, word ptr [di+U_START]
        mov     word ptr [take_start], ax
        mov     ax, word ptr [di+U_START+2]
        mov     word ptr [take_start+2], ax
        mov     byte ptr [take_match], 1
        push    es
        mov     al, byte ptr [take_drive]
        call    find_take_dpb
        pop     es
        jc      take_unit_lost
        mov     cl, al
        mov     al, byte ptr [take_first]
        dec     al
        cmp     al, byte ptr [unit_count]
        jbe     take_unit_full
        mov     byte ptr [take_first], al
        xor     ah, ah
        mov     bx, ax
        mov     byte ptr [take_letter+bx], cl
        mov     ah, UNIT_SIZE
        mul     ah
        add     ax, offset unit_table
        push    es
        push    di
        push    ds
        pop     es
        mov     si, di
        mov     di, ax
        mov     cx, UNIT_SIZE
        rep     movsb
        sub     di, UNIT_SIZE
        ; DOS rebuilds the drive's parameters from this driver
        or      byte ptr [di+U_XFLAGS], XF_CHANGED
        pop     di
        pop     es
        call    save_dev_name
        mov     al, byte ptr [take_letter+bx]
        mov     ah, al
        mov     bl, byte ptr [di+U_FLAGS]
        mov     dx, offset msg_taken
        call    print_device_line
take_unit_full:
        ret
take_unit_lost:
        mov     dx, offset msg_bios_owned       ; no volume of DOS's matches
        call    print_ownership_device
        ret
take_unit endp

; The DPB of letter CL while the built-in driver has it as its unit CL.
; -> ES:BX, CF if none. Preserves AX.
find_letter_dpb proc near
        push    ax
        mov     ah, 52h
        int     21h
        les     bx, es:[bx]
fld_next:
        cmp     bx, 0FFFFh
        je      fld_none
        cmp     byte ptr es:[bx], cl
        jne     fld_skip
        cmp     byte ptr es:[bx+1], cl
        jne     fld_none
        pop     ax
        clc
        ret
fld_skip:
        les     bx, es:[bx+19h]
        jmp     short fld_next
fld_none:
        pop     ax
        stc
        ret
find_letter_dpb endp

; INIT end: point the DPB of each taken-over drive at this driver.
take_over_dpbs proc near
        mov     al, byte ptr [take_first]
tod_next:
        cmp     al, MAX_UNITS
        jae     tod_done
        xor     ah, ah
        mov     si, ax
        push    ax
        mov     cl, byte ptr [take_letter+si]
        call    find_letter_dpb
        pop     ax
        jc      tod_skip
        mov     byte ptr es:[bx+1], al          ; our unit
        mov     word ptr es:[bx+13h], offset take_header
        mov     word ptr es:[bx+15h], cs
        mov     byte ptr es:[bx+18h], 0FFh      ; rebuild before use
tod_skip:
        inc     al
        jmp     short tod_next
tod_done:
        ret
take_over_dpbs endp
endif
msg_bios_owned db '  BIOS/DOS-owned device skipped: $'
msg_ownership_failed db '  Disk ownership query failed; device skipped: $'
msg_ownership_unknown db '  GET DISK INFO unsupported; BIOS ownership unknown.',13,10,'$'

; One line per device, after its last unit:
;   HA 0:SCSI ID 0:Lun 0: VENDOR PRODUCT Fixed Disk C:-H:
;   HA 0:SCSI ID 1:Lun 2: VENDOR PRODUCT Removable Media J: (empty)
; With the 49 columns of print_address and the name, "Removable Media",
; two letters and " (empty)" stay inside 80 columns.
dev_open        db      0               ; a device line is pending
dev_i13         db      0               ; an INT 13h drive, maybe no unit
dev_fs          dw      0               ; NTFS/exFAT text of note_fs, or 0
dev_first       db      0               ; its first and last drive (0 = A:)
dev_last        db      0
dev_flags       db      0               ; UF_REMOVABLE
dev_media       db      0               ; UF_MEDIA, UF_EXFAT of any of its units
dev_name        db      24 dup (' ')    ; vendor and product

; Unit DI (the unit_count'th) belongs to the current device.
note_unit proc near
        mov     al, byte ptr [first_drive]
        add     al, byte ptr [unit_count]
        cmp     byte ptr [dev_units], 0
        jne     note_unit_more
        mov     byte ptr [dev_open], 1
        mov     byte ptr [dev_first], al
        mov     byte ptr [dev_media], 0
        mov     ah, byte ptr [di+U_FLAGS]
        and     ah, UF_REMOVABLE
        mov     byte ptr [dev_flags], ah
        call    save_dev_name
note_unit_more:
        mov     byte ptr [dev_last], al
        mov     al, byte ptr [di+U_FLAGS]
        and     al, UF_MEDIA or UF_EXFAT
        or      byte ptr [dev_media], al
        ret
note_unit endp

; Vendor and product of inquiry_data into dev_name. Keeps all registers.
save_dev_name proc near
        push    si
        push    di
        push    cx
        push    es
        push    ds
        pop     es
        mov     si, offset inquiry_data+8
        mov     di, offset dev_name
        mov     cx, 24
        rep     movsb
        pop     es
        pop     cx
        pop     di
        pop     si
        ret
save_dev_name endp

; The line of the pending device, if any.  A device with an INT 13h drive
; but no unit (an NTFS disk for NTFS.SYS) gets its line with "(no letter)",
; or "(NTFS, no letter)" when note_fs saw a file system with an OpenASPI
; driver, so the device list and the INT 13h lines show the same devices
; (issue #5 by usbbios476).
close_device proc near
        cmp     byte ptr [dev_open], 0
        jne     close_device_open
        cmp     byte ptr [dev_i13], 0
        je      close_device_done
        mov     bl, byte ptr [dev_flags]
        mov     dx, offset msg_no_letter
        cmp     word ptr [dev_fs], 0
        je      close_device_nofs
        mov     dx, offset msg_fs_open          ; "(" NTFS ", no letter)"
close_device_nofs:
        mov     al, 0FFh
        jmp     short close_device_line
close_device_open:
        ; "(exFAT)": EXFAT.SYS serves the letter; "(NTFS, empty)": a
        ; removable device whose medium only NTFS.SYS reads, under a
        ; letter of its own
        mov     byte ptr [dev_open], 0
        xor     dx, dx
        mov     bl, byte ptr [dev_flags]
        test    byte ptr [dev_media], UF_EXFAT
        jz      close_device_notex
        mov     dx, offset msg_exfat_unit
        jmp     short close_device_print
close_device_notex:
        test    bl, UF_REMOVABLE
        jz      close_device_print
        test    byte ptr [dev_media], UF_MEDIA
        jnz     close_device_print
        mov     dx, offset msg_no_media
        cmp     word ptr [dev_fs], 0
        je      close_device_print
        mov     dx, offset msg_fs_pend_open
close_device_print:
        mov     al, byte ptr [dev_first]
        mov     ah, byte ptr [dev_last]
close_device_line:
        call    print_device_line
close_device_done:
        mov     byte ptr [dev_i13], 0
        mov     word ptr [dev_fs], 0
        ret
close_device endp

; The scan_* device with dev_name: drives AL to AH (0 = A:; AL = 0FFh: no
; letter), BL = U_FLAGS (UF_REMOVABLE), DX = text after the letters or 0.
; Keeps SI and DI.
print_device_line proc near
        push    dx
        push    ax
        push    bx
        call    print_ha_title
        call    print_address
        mov     dl, ' '
        mov     ah, 02h
        int     21h
        push    si
        mov     si, offset dev_name
        call    print_vendor_product
        pop     si
        pop     bx
        mov     dx, offset msg_fixed
        test    bl, UF_REMOVABLE
        jz      device_line_kind
        mov     dx, offset msg_removable
device_line_kind:
        mov     ah, 09h
        int     21h
        pop     ax
        cmp     al, 0FFh
        je      device_line_tail
        push    ax
        call    print_letter
        pop     ax
        cmp     ah, al
        je      device_line_tail
        push    ax
        mov     dl, '-'
        mov     ah, 02h
        int     21h                             ; AL = DL afterwards
        pop     ax
        mov     al, ah
        call    print_letter
device_line_tail:
        pop     dx
        or      dx, dx
        jz      device_line_end
        mov     ah, 09h
        int     21h
        push    cx
        mov     cx, offset msg_fs_close
        cmp     dx, offset msg_fs_open
        je      device_line_fs
        mov     cx, offset msg_fs_pending
        cmp     dx, offset msg_fs_pend_open
        jne     device_line_nofs
device_line_fs:
        mov     dx, word ptr [dev_fs]
        int     21h
        mov     dx, cx
        int     21h
device_line_nofs:
        pop     cx
device_line_end:
        mov     dx, offset msg_crlf
        mov     ah, 09h
        int     21h
        ret
print_device_line endp

; "X:" for drive AL (0 = A:)
print_letter proc near
        mov     dl, al
        add     dl, 'A'
        mov     ah, 02h
        int     21h
        mov     dl, ':'
        int     21h
        ret
print_letter endp

print_digit proc near
        push    bx
        push    cx
        xor     ah, ah
        mov     bx, 10
        xor     cx, cx
print_digit_divide:
        xor     dx, dx
        div     bx
        push    dx
        inc     cx
        or      ax, ax
        jnz     print_digit_divide
print_digit_one:
        pop     dx
        add     dl, '0'
        mov     ah, 02h
        int     21h
        loop    print_digit_one
        pop     cx
        pop     bx
        ret
print_digit endp

; Probe the extended DOS API with a deliberately invalid drive, so no disk
; access or recursion into an uninitialized unit is necessary. Older DOS
; returns AL=0 with no structure; a supported API reports invalid drive.
; Initialization-only feature gate: a FAT32-looking BPB alone cannot make an
; older DOS kernel understand the extended block interface. Record a positive
; kernel qualification before advertising the corresponding IOCTL capability.
; Can the kernel take sectors larger than 512 bytes? MS-DOS 7.1 and EDR-DOS
; (SvarDOS) size their buffers by the BPBs drivers hand over at INIT. The
; FreeDOS kernel (OEM FDh) keeps 512-byte buffers, and a larger BPB breaks its
; other drives: there ASPIDSK stays at 512 bytes, /SEC:n is ignored, larger
; media are refused.
detect_sector_kernel proc near
        mov     ah, 30h
        int     21h
        cmp     bh, 0FDh                        ; FreeDOS
        jne     sector_kernel_large
        mov     byte ptr [sec_shift_max], 0
        mov     byte ptr [sec_shift_grow], 0
        cmp     byte ptr [opt_sec], 0
        je      sector_kernel_done
        mov     dx, offset msg_sec_freedos
        mov     ah, 09h
        int     21h
        ret
sector_kernel_large:
        mov     byte ptr [sec_shift_grow], 1    ; media found now size DOS
sector_kernel_done:
        ret
detect_sector_kernel endp
msg_sec_freedos db      '  /SEC ignored: FreeDOS takes 512-byte sectors only', 13, 10, '$'

detect_fat32_kernel proc near
        push    es
        push    ds
        push    cs
        pop     es
        push    cs
        pop     ds
        mov     ax, 7303h
        mov     cx, 44
        mov     dx, offset fat32_probe_path
        mov     di, offset fat32_probe_buffer
        int     21h
        jnc     fat32_probe_done
        cmp     ax, 0Fh
        jne     fat32_probe_done
        mov     byte ptr [fat32_enabled], 1
fat32_probe_done:
        pop     ds
        pop     es
        ret
detect_fat32_kernel endp
fat32_probe_path db '[:\',0
fat32_probe_buffer db 44 dup (0)

msg_no_manager  db      'No ASPI manager (SCSIMGR$) - not installed', 13, 10, '$'
msg_no_media    db      ' (empty)$'
msg_no_letter   db      '(no letter)$'
msg_fs_open     db      '($'
msg_fs_close    db      ', no letter)$'
msg_fs_pend_open db    ' ($'
msg_fs_pending  db      ', pending)$'
msg_exfat_unit  db      ' (exFAT, pending)$'
msg_fs_ntfs     db      'NTFS$'
msg_fs_exfat    db      'exFAT$'
msg_fixed       db      ' Fixed Disk $'
msg_removable   db      ' Removable Media $'
msg_crlf        db      13, 10, '$'
