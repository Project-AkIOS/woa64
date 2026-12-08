/*++

  Woa64Ufs: UFS host controller interface (JEDEC UFSHCI) and the Samsung (Exynos) vendor registers used by the
  Google Tensor G3 UFS host.

  SPDX-License-Identifier: BSD-2-Clause-Patent

--*/

#pragma once

//
// Standard UFSHCI registers (offsets from the host controller base)
//
#define UFS_CAP               0x00
#define UFS_VER               0x08
#define UFS_IS                0x20
#define UFS_IE                0x24
#define UFS_HCS               0x30
#define UFS_HCE               0x34
#define UFS_UECPA             0x38
#define UFS_UECDL             0x3C
#define UFS_UECN              0x40
#define UFS_UECT              0x44
#define UFS_UECDME            0x48
#define UFS_UTRIACR           0x4C
#define UFS_UTRLBA            0x50
#define UFS_UTRLBAU           0x54
#define UFS_UTRLDBR           0x58
#define UFS_UTRLCLR           0x5C
#define UFS_UTRLRSR           0x60
#define UFS_UTMRLBA           0x70
#define UFS_UTMRLBAU          0x74
#define UFS_UTMRLDBR          0x78
#define UFS_UTMRLCLR          0x7C
#define UFS_UTMRLRSR          0x80
#define UFS_UICCMD            0x90
#define UFS_UCMDARG1          0x94
#define UFS_UCMDARG2          0x98
#define UFS_UCMDARG3          0x9C

// CAP
#define CAP_NUTRS(Cap)        (((Cap) & 0x1F) + 1)
#define CAP_NUTMRS(Cap)       ((((Cap) >> 16) & 0x7) + 1)
#define CAP_64AS              (1u << 24)

// IS / IE
#define IS_UTRCS              (1u << 0)
#define IS_UDEPRI             (1u << 1)
#define IS_UE                 (1u << 2)
#define IS_UTMS               (1u << 3)
#define IS_UPMS               (1u << 4)
#define IS_UHXS               (1u << 5)
#define IS_UHES               (1u << 6)
#define IS_ULLS               (1u << 7)
#define IS_ULSS               (1u << 8)
#define IS_UTMRCS             (1u << 9)
#define IS_UCCS               (1u << 10)
#define IS_DFES               (1u << 11)
#define IS_UTPES              (1u << 12)
#define IS_HCFES              (1u << 16)
#define IS_SBFES              (1u << 17)
#define IS_ERRORS             (IS_UE | IS_DFES | IS_UTPES | IS_HCFES | IS_SBFES)

// HCS
#define HCS_DP                (1u << 0)
#define HCS_UTRLRDY           (1u << 1)
#define HCS_UTMRLRDY          (1u << 2)
#define HCS_UCRDY             (1u << 3)

//
// Samsung vendor HCI registers: a second block at HCI base + 0x1100. A request slot must be marked as carrying a
// SCSI command (bit set) or a NOP/query (bit clear) before its doorbell is rung, or the host rejects it.
//
#define UFS_VS_HCI            0x1100
#define VS_UTRL_NEXUS_TYPE    (UFS_VS_HCI + 0x40)
#define VS_UTMRL_NEXUS_TYPE   (UFS_VS_HCI + 0x44)

//
// UTP transfer request descriptor (UTRD), 32 bytes
//
#define UTRD_CT_UFS           (1u << 28)
#define UTRD_DD_NONE          (0u << 25)
#define UTRD_DD_WRITE         (1u << 25)            // host to device
#define UTRD_DD_READ          (2u << 25)            // device to host
#define UTRD_INTERRUPT        (1u << 24)
#define OCS_SUCCESS           0x00
#define OCS_INVALID           0x0F

typedef struct _UTRD {
    ULONG   Dw0;                                    // CT, DD, I
    ULONG   Dunl;
    ULONG   Ocs;                                    // overall command status, bits 7:0
    ULONG   Dunu;
    ULONG   UcdBa;                                  // command descriptor base, 128-byte aligned
    ULONG   UcdBaU;
    USHORT  RespLength;                             // response UPIU length, in dwords
    USHORT  RespOffset;                             // response UPIU offset, in dwords
    USHORT  PrdtLength;                             // PRDT entries
    USHORT  PrdtOffset;                             // PRDT offset, in dwords
} UTRD, *PUTRD;

C_ASSERT (sizeof (UTRD) == 32);

//
// Physical region description table entry, 16 bytes. The Exynos host takes at most 4 KiB per entry
// (its vendor TX/RXPRDT_ENTRY_SIZE is 12).
//
typedef struct _PRDT_ENTRY {
    ULONG   Dba;
    ULONG   DbaU;
    ULONG   Reserved;
    ULONG   Dbc;                                    // byte count - 1, bits 17:0
} PRDT_ENTRY, *PPRDT_ENTRY;

C_ASSERT (sizeof (PRDT_ENTRY) == 16);

#define PRDT_ENTRY_MAX_BYTES  0x1000

//
// UPIUs
//
#define UPIU_TYPE_NOP_OUT          0x00
#define UPIU_TYPE_COMMAND          0x01
#define UPIU_TYPE_QUERY_REQUEST    0x16
#define UPIU_TYPE_NOP_IN           0x20
#define UPIU_TYPE_RESPONSE         0x21
#define UPIU_TYPE_QUERY_RESPONSE   0x36

#define UPIU_FLAG_READ        0x40
#define UPIU_FLAG_WRITE       0x20

#pragma pack(push, 1)

typedef struct _UPIU_COMMAND {
    UCHAR   TransactionType;
    UCHAR   Flags;
    UCHAR   Lun;
    UCHAR   TaskTag;
    UCHAR   CommandSetType;                         // 0: SCSI
    UCHAR   Reserved1[3];
    UCHAR   TotalEhsLength;
    UCHAR   Reserved2;
    UCHAR   DataSegmentLength[2];                   // big endian
    UCHAR   ExpectedDataTransferLength[4];          // big endian
    UCHAR   Cdb[16];
} UPIU_COMMAND, *PUPIU_COMMAND;

typedef struct _UPIU_RESPONSE {
    UCHAR   TransactionType;
    UCHAR   Flags;
    UCHAR   Lun;
    UCHAR   TaskTag;
    UCHAR   CommandSetType;
    UCHAR   Reserved1;
    UCHAR   Response;                               // 0: target success
    UCHAR   Status;                                 // SCSI status
    UCHAR   TotalEhsLength;
    UCHAR   DeviceInformation;
    UCHAR   DataSegmentLength[2];
    UCHAR   ResidualTransferCount[4];
    UCHAR   Reserved2[16];
    UCHAR   SenseDataLength[2];                     // the data segment: sense length, then sense data
    UCHAR   SenseData[18];
} UPIU_RESPONSE, *PUPIU_RESPONSE;

//
// UTP task management request descriptor (UTMRD), 80 bytes: header, request UPIU, response UPIU
//
#define UPIU_TYPE_TM_REQUEST       0x04
#define UPIU_TYPE_TM_RESPONSE      0x24
#define TM_ABORT_TASK              0x01
#define TM_LOGICAL_UNIT_RESET      0x08
#define TM_SERVICE_COMPLETE        0x00
#define TM_SERVICE_SUCCEEDED       0x08

typedef struct _UPIU_TM {
    UCHAR   TransactionType;
    UCHAR   Flags;
    UCHAR   Lun;
    UCHAR   TaskTag;
    UCHAR   Reserved1;
    UCHAR   Function;                               // request: TM function; response: reserved
    UCHAR   Response;                               // response only
    UCHAR   Reserved2;
    UCHAR   TotalEhsLength;
    UCHAR   Reserved3;
    UCHAR   DataSegmentLength[2];
    UCHAR   Param1[4];                              // big endian: request LUN / response service response
    UCHAR   Param2[4];                              // request: task tag to manage
    UCHAR   Param3[4];
    UCHAR   Reserved4[8];
} UPIU_TM, *PUPIU_TM;

#pragma pack(pop)

typedef struct _UTMRD {
    ULONG   Dw0;                                    // I (bit 24)
    ULONG   Reserved1;
    ULONG   Ocs;
    ULONG   Reserved2;
    UPIU_TM Request;
    UPIU_TM Response;
} UTMRD, *PUTMRD;

C_ASSERT (sizeof (UPIU_TM) == 32);
C_ASSERT (sizeof (UTMRD) == 80);

C_ASSERT (sizeof (UPIU_COMMAND) == 32);
