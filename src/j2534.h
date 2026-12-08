/* SPDX-License-Identifier: Apache-2.0
 * SAE J2534-1 v04.04 definitions (industry interface, 32-bit ABI). */
#ifndef OP2_J2534_H
#define OP2_J2534_H
#include <stdint.h>

#define PM_DATA_LEN 4128

typedef struct {
    uint32_t ProtocolID;
    uint32_t RxStatus;
    uint32_t TxFlags;
    uint32_t Timestamp;
    uint32_t DataSize;
    uint32_t ExtraDataIndex;
    unsigned char Data[PM_DATA_LEN];
} PASSTHRU_MSG;

typedef struct { uint32_t Parameter; uint32_t Value; } SCONFIG;
typedef struct { uint32_t NumOfParams; SCONFIG *ConfigPtr; } SCONFIG_LIST;
typedef struct { uint32_t NumOfBytes; unsigned char *BytePtr; } SBYTE_ARRAY;

/* Protocol IDs */
#define J1850VPW 1
#define J1850PWM 2
#define ISO9141 3
#define ISO14230 4
#define CAN 5
#define ISO15765 6
#define SCI_A_ENGINE 7
#define SCI_A_TRANS 8
#define SCI_B_ENGINE 9
#define SCI_B_TRANS 10

/* Error codes */
#define STATUS_NOERROR 0x00
#define ERR_NOT_SUPPORTED 0x01
#define ERR_INVALID_CHANNEL_ID 0x02
#define ERR_INVALID_PROTOCOL_ID 0x03
#define ERR_NULL_PARAMETER 0x04
#define ERR_INVALID_IOCTL_VALUE 0x05
#define ERR_INVALID_FLAGS 0x06
#define ERR_FAILED 0x07
#define ERR_DEVICE_NOT_CONNECTED 0x08
#define ERR_TIMEOUT 0x09
#define ERR_INVALID_MSG 0x0A
#define ERR_INVALID_TIME_INTERVAL 0x0B
#define ERR_EXCEEDED_LIMIT 0x0C
#define ERR_INVALID_MSG_ID 0x0D
#define ERR_DEVICE_IN_USE 0x0E
#define ERR_INVALID_IOCTL_ID 0x0F
#define ERR_BUFFER_EMPTY 0x10
#define ERR_BUFFER_FULL 0x11
#define ERR_BUFFER_OVERFLOW 0x12
#define ERR_PIN_INVALID 0x13
#define ERR_CHANNEL_IN_USE 0x14
#define ERR_MSG_PROTOCOL_ID 0x15
#define ERR_INVALID_FILTER_ID 0x16
#define ERR_NO_FLOW_CONTROL 0x17
#define ERR_NOT_UNIQUE 0x18
#define ERR_INVALID_BAUDRATE 0x19
#define ERR_INVALID_DEVICE_ID 0x1A

/* Ioctl IDs */
#define GET_CONFIG 0x01
#define SET_CONFIG 0x02
#define READ_VBATT 0x03
#define FIVE_BAUD_INIT 0x04
#define FAST_INIT 0x05
#define CLEAR_TX_BUFFER 0x07
#define CLEAR_RX_BUFFER 0x08
#define CLEAR_PERIODIC_MSGS 0x09
#define CLEAR_MSG_FILTERS 0x0A
#define CLEAR_FUNCT_MSG_LOOKUP_TABLE 0x0B
#define ADD_TO_FUNCT_MSG_LOOKUP_TABLE 0x0C
#define DELETE_FROM_FUNCT_MSG_LOOKUP_TABLE 0x0D
#define READ_PROG_VOLTAGE 0x0E

/* Config parameters */
#define DATA_RATE 0x01
#define LOOPBACK 0x03

/* Filter types */
#define PASS_FILTER 0x01
#define BLOCK_FILTER 0x02
#define FLOW_CONTROL_FILTER 0x03

/* RxStatus bits */
#define TX_MSG_TYPE 0x01
#define START_OF_MESSAGE 0x02
#define RX_BREAK 0x04
#define TX_INDICATION 0x08
#define ISO15765_PADDING_ERROR 0x10
#define ISO15765_ADDR_TYPE 0x80

/* TxFlags */
#define ISO15765_FRAME_PAD 0x40
#define CAN_29BIT_ID 0x100

#endif
