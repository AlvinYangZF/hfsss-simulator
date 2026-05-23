#ifndef __HFSSS_VHOST_USER_PROTO_H
#define __HFSSS_VHOST_USER_PROTO_H

#include <stdint.h>

/* -----------------------------------------------------------------------
 * vhost-user message types (QEMU vhost-user spec)
 * ----------------------------------------------------------------------- */
#define VHOST_USER_NONE                  0
#define VHOST_USER_GET_FEATURES          1
#define VHOST_USER_SET_FEATURES          2
#define VHOST_USER_SET_OWNER             3
#define VHOST_USER_RESET_OWNER           4
#define VHOST_USER_SET_MEM_TABLE         5
#define VHOST_USER_SET_LOG_BASE          6
#define VHOST_USER_SET_LOG_FD            7
#define VHOST_USER_SET_VRING_NUM         8
#define VHOST_USER_SET_VRING_ADDR        9
#define VHOST_USER_SET_VRING_BASE        10
#define VHOST_USER_GET_VRING_BASE        11
#define VHOST_USER_SET_VRING_KICK        12
#define VHOST_USER_SET_VRING_CALL        13
#define VHOST_USER_SET_VRING_ERR         14
#define VHOST_USER_GET_PROTOCOL_FEATURES 15
#define VHOST_USER_SET_PROTOCOL_FEATURES 16
#define VHOST_USER_GET_QUEUE_NUM         17
#define VHOST_USER_SET_VRING_ENABLE      18
#define VHOST_USER_GET_CONFIG            24
#define VHOST_USER_SET_CONFIG            25

/* -----------------------------------------------------------------------
 * vhost-user feature bits
 * ----------------------------------------------------------------------- */
#define VHOST_USER_F_PROTOCOL_FEATURES   30

/* Protocol feature bits (negotiated via GET/SET_PROTOCOL_FEATURES) */
#define VHOST_USER_PROTOCOL_F_MQ         0
#define VHOST_USER_PROTOCOL_F_LOG_SHMFD  1
#define VHOST_USER_PROTOCOL_F_CONFIG     9

/* -----------------------------------------------------------------------
 * virtio feature bits for block device
 * ----------------------------------------------------------------------- */
#define VIRTIO_BLK_F_SIZE_MAX     1
#define VIRTIO_BLK_F_SEG_MAX      2
#define VIRTIO_BLK_F_GEOMETRY     4
#define VIRTIO_BLK_F_BLK_SIZE     6
#define VIRTIO_BLK_F_FLUSH        9
#define VIRTIO_BLK_F_DISCARD      13
#define VIRTIO_BLK_F_WRITE_ZEROES 14
#define VIRTIO_F_VERSION_1        32

/* -----------------------------------------------------------------------
 * virtio-blk request types
 * ----------------------------------------------------------------------- */
#define VIRTIO_BLK_T_IN           0   /* read */
#define VIRTIO_BLK_T_OUT          1   /* write */
#define VIRTIO_BLK_T_FLUSH        4
#define VIRTIO_BLK_T_DISCARD      11
#define VIRTIO_BLK_T_WRITE_ZEROES 13

/* virtio-blk status codes */
#define VIRTIO_BLK_S_OK           0
#define VIRTIO_BLK_S_IOERR        1
#define VIRTIO_BLK_S_UNSUPP       2

/* -----------------------------------------------------------------------
 * Virtio ring descriptor flags
 * ----------------------------------------------------------------------- */
#define VRING_DESC_F_NEXT     1
#define VRING_DESC_F_WRITE    2
#define VRING_DESC_F_INDIRECT 4

/* -----------------------------------------------------------------------
 * Virtio ring structures
 * ----------------------------------------------------------------------- */

/* Virtio ring descriptor */
struct vring_desc {
    uint64_t addr;    /* guest physical address */
    uint32_t len;
    uint16_t flags;   /* VRING_DESC_F_NEXT=1, VRING_DESC_F_WRITE=2, VRING_DESC_F_INDIRECT=4 */
    uint16_t next;
};

struct vring_avail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[];  /* variable length */
};

struct vring_used_elem {
    uint32_t id;
    uint32_t len;
};

struct vring_used {
    uint16_t flags;
    uint16_t idx;
    struct vring_used_elem ring[];
};

/* -----------------------------------------------------------------------
 * virtio-blk structures
 * ----------------------------------------------------------------------- */

/* virtio-blk request header (device-readable, placed first in descriptor chain) */
struct virtio_blk_outhdr {
    uint32_t type;
    uint32_t ioprio;
    uint64_t sector;
};

/* virtio-blk device config (exchanged via GET_CONFIG / SET_CONFIG) */
struct virtio_blk_config {
    uint64_t capacity;            /* in 512-byte sectors */
    uint32_t size_max;
    uint32_t seg_max;
    /* geometry */
    uint16_t cylinders;
    uint8_t  heads;
    uint8_t  sectors;
    uint32_t blk_size;            /* logical block size */
    /* topology */
    uint8_t  physical_block_exp;
    uint8_t  alignment_offset;
    uint16_t min_io_size;
    uint32_t opt_io_size;
};

/* -----------------------------------------------------------------------
 * vhost-user message structures
 * ----------------------------------------------------------------------- */

/* vhost-user memory region descriptor */
struct vhost_user_mem_region {
    uint64_t guest_phys_addr;
    uint64_t memory_size;
    uint64_t userspace_addr;
    uint64_t mmap_offset;
};

/* vhost-user message framing constants */
#define VHOST_USER_HDR_SIZE          12
#define VHOST_USER_MAX_FDS           8
#define VHOST_USER_MAX_MEM_REGIONS   8
#define VHOST_USER_VERSION           1
#define VHOST_USER_REPLY_MASK        (1 << 2)

/* vhost-user wire message */
struct vhost_user_msg {
    uint32_t request;
    uint32_t flags;
    uint32_t size;    /* payload size in bytes */
    union {
        uint64_t u64;
        struct {
            uint32_t index;
            uint32_t num;
        } vring_state;
        struct {
            uint32_t index;
            uint64_t desc_addr;   /* guest physical */
            uint64_t used_addr;   /* guest physical */
            uint64_t avail_addr;  /* guest physical */
            uint64_t log_addr;
        } __attribute__((packed)) vring_addr;
        struct {
            uint32_t num_regions;
            uint32_t padding;
            struct vhost_user_mem_region regions[VHOST_USER_MAX_MEM_REGIONS];
        } mem_table;
        struct {
            uint32_t offset;
            uint32_t size;
            uint32_t flags;
            uint8_t  region[256];
        } config;
    } payload;
} __attribute__((packed));

#endif /* __HFSSS_VHOST_USER_PROTO_H */
