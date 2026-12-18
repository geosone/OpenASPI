; Wire definitions, not one interchangeable SRB layout. Host inquiry, device
; type and execute-SCSI commands share a header but have different payloads.
; For execute-SCSI, autosense starts immediately after the ACTUAL CDB length,
; not after a maximum-size CDB array. Negotiate residual-count support before
; interpreting a returned buffer length as a transferred-byte count.

; ASPI for DOS SCSI Request Block offsets and constants.
; Keep these byte-for-byte in sync with include/openaspi/aspi.h.

SRB_Cmd                 equ     00h
SRB_Status              equ     01h
SRB_HaId                equ     02h
SRB_Flags               equ     03h
SRB_Hdr_Rsvd            equ     04h

HA_Count                equ     08h
HA_SCSI_ID              equ     09h
HA_ManagerId            equ     0Ah
HA_Identifier           equ     1Ah
HA_Unique               equ     2Ah
HA_U_HOTPLUG            equ     80h     ; HA_Unique+2: targets hot plug
HA_ExtFlags             equ     3Ah
HA_EXT_RESIDUAL         equ     0002h
; GET DISK INFO byte 0Eh (reserved in ASPI) holds the drive's class: 01h a
; floppy-type drive (EUSBASPI: a USB UFI or SFF-8070i interface), as the
; USB device itself says; ASPIFDD takes those
HA_EXT_FLOPPY           equ     0004h
SRB_DiskClass           equ     0Eh
DISK_CLASS_FLOPPY       equ     01h
; A host inquiry asks for HA_ExtFlags with signature AA55h and the wanted
; byte count in its header; a manager that fills them answers 55AAh and the
; count it returned. Anything else means no extensions, whatever 3Ah holds.
HA_EXT_REQUEST          equ     0AA55h
HA_EXT_REPLY            equ     055AAh

; Before a host inquiry on srb: request the two-byte extension flags.
HA_EXT_ASK macro
        mov     word ptr [srb+SRB_Hdr_Rsvd], HA_EXT_REQUEST
        mov     word ptr [srb+SRB_Hdr_Rsvd+2], 2
endm

; After a completed host inquiry: reg = HA_ExtFlags when the manager
; acknowledged the request, else 0. Changes flags only.
HA_EXT_GET macro reg
        local none, done
        cmp     word ptr [srb+SRB_Hdr_Rsvd], HA_EXT_REPLY
        jne     none
        cmp     byte ptr [srb+SRB_Hdr_Rsvd+2], 2
        jb      none
        mov     reg, word ptr [srb+HA_ExtFlags]
        jmp     short done
none:
        xor     reg, reg
done:
endm

SRB_Target              equ     08h
SRB_Lun                 equ     09h
SRB_DeviceType          equ     0Ah

; GET DISK INFO (06h), not execute-SCSI buffer fields.
SRB_DriveFlags          equ     0Ah
SRB_Int13DriveInfo      equ     0Bh
SRB_Heads               equ     0Ch
SRB_Sectors             equ     0Dh
DISK_NOT_INT13          equ     00h
DISK_INT13_AND_DOS      equ     01h
DISK_INT13              equ     02h

SRB_BufLen              equ     0Ah
SRB_SenseLen            equ     0Eh
SRB_BufPointer          equ     0Fh
SRB_LinkPointer         equ     13h
SRB_CDBLen              equ     17h
SRB_HaStat              equ     18h
SRB_TargStat            equ     19h
SRB_PostProc            equ     1Ah
SRB_Workspace           equ     1Eh
SRB_CDB                 equ     40h     ; sense follows actual SRB_CDBLen bytes

SC_HA_INQUIRY           equ     00h
SC_GET_DEV_TYPE         equ     01h
SC_EXEC_SCSI_CMD        equ     02h
SC_ABORT_SRB            equ     03h
SC_RESET_DEV            equ     04h
SC_SET_HA_PARMS         equ     05h
SC_GET_DISK_INFO        equ     06h

SS_PENDING              equ     00h
SS_COMP                 equ     01h
SS_ABORTED              equ     02h
SS_ABORT_FAIL           equ     03h
SS_ERR                  equ     04h
SS_INVALID_CMD          equ     80h
SS_INVALID_HA           equ     81h
SS_NO_DEVICE            equ     82h

SRB_POSTING             equ     01h
SRB_LINKING             equ     02h
SRB_RESIDUAL            equ     04h
SRB_DIR_AUTO            equ     00h
SRB_DIR_IN              equ     08h
SRB_DIR_OUT             equ     10h
SRB_DIR_NONE            equ     18h

ASPI_SRB_SIZE           equ     SRB_CDB + 16 + 32
ASPI_DEV_DISK           equ     00h
ASPI_DEV_TAPE           equ     01h
ASPI_DEV_CDA            equ     05h
ASPI_DEV_OPTICAL        equ     07h     ; optical memory (MO)
