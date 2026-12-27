/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#ifndef _RENKU_VENUS_PROTOCOL_H_
#define _RENKU_VENUS_PROTOCOL_H_

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__cplusplus) && __cplusplus >= 201103L
#define VENUS_STATIC_ASSERT_TAG(tag, cond, msg) static_assert((cond), msg)
#elif !defined(__cplusplus) && defined(__STDC_VERSION__) \
	&& __STDC_VERSION__ >= 201112L
#define VENUS_STATIC_ASSERT_TAG(tag, cond, msg) _Static_assert((cond), msg)
#elif defined(__COUNTER__)
#define _VENUS_SA_JOIN3_INNER(a, b, c) a##b##_##c
#define _VENUS_SA_JOIN3(a, b, c) _VENUS_SA_JOIN3_INNER(a, b, c)
#define VENUS_STATIC_ASSERT_TAG(tag, cond, msg) \
	typedef char _VENUS_SA_JOIN3(venus_sa_, tag, __COUNTER__)[(cond) ? 1 : -1]
#else
/* Pre-C11/C++11 without __COUNTER__ (e.g. GCC 2.95): tag prevents collisions */
#define _VENUS_SA_JOIN3_INNER(a, b, c) a##b##_##c
#define _VENUS_SA_JOIN3(a, b, c) _VENUS_SA_JOIN3_INNER(a, b, c)
#define VENUS_STATIC_ASSERT_TAG(tag, cond, msg) \
	typedef char _VENUS_SA_JOIN3(venus_sa_, tag, __LINE__)[(cond) ? 1 : -1]
#endif

#define _VENUS_PROTO_ASSERT(cond, msg) \
	VENUS_STATIC_ASSERT_TAG(proto, (cond), msg)
#define VENUS_STATIC_ASSERT(cond, msg) \
	VENUS_STATIC_ASSERT_TAG(ext, (cond), msg)

/* -------------------------------------------------------------------------- */
/* Byte Order, Versioning & Untrusted Peer Validation Rules                   */
/* -------------------------------------------------------------------------- */
/*
 * Endianness & Versioning:
 * - All multi-byte fields, BAR0 registers, SHM ring/directory fields, and
 *   wire payloads are little-endian (x86_64 host / Linux microVM guest).
 *   ASCII FourCC magic constants ("VENU"=0x554E4556, "VMSG"=0x47534D56,
 *   "RDCR"=0x52434452, "TCVR"=0x52564354) are encoded in little-endian order.
 * - On protocol_version mismatch in VENUS_CMD_HELLO, the peer rejects the
 *   handshake with VENUS_ERR_PROTONOSUPPORT; control-socket venus_ctrl_msg
 *   handshakes validate magic == VENUS_CTRL_MAGIC (no version field).
 *
 * Untrusted-Peer & TOCTOU Validation Rules (mandatory for both sides):
 * 1. Copy-before-validate: BAR2/BAR4 shared memory is concurrently writable by
 *    the peer. Receivers MUST copy the venus_msg_header, fixed payload struct,
 *    and any inline bytes from the ring/SHM into private local storage BEFORE
 *    validating any field, and MUST NOT re-read validated fields from SHM.
 *    Advisory SHM fields (host_ring_lock, client_slot_mask, next_*_id) MUST NOT
 *    be trusted or spun on as authoritative locks by the host/broker.
 * 2. Message framing: payload_size MUST be <= VENUS_MAX_MSG_PAYLOAD, MUST fit
 *    within the available contiguous/wrapped ring payload bytes, and MUST match
 *    the opcode's expected framing:
 *    - 0 for zero-payload opcodes (KMS_GET_CONFIG, VIDEO_QUERY_CAPS,
 *      AUDIO_QUERY, VENUS_EVT_GUEST_SHUTDOWN), status-only VENUS_RSP_GENERIC
 *      replies, and error replies (venus_msg_header.status < 0 on any opcode);
 *    - 0..VENUS_MAX_MSG_PAYLOAD (typically sizeof(uint64_t) for nonce-carrying
 *      pings) echoed verbatim from VENUS_CMD_PING for VENUS_RSP_PONG;
 *    - sizeof(struct venus_rsp_blob_sync_dirty_range) (16 bytes) for
 *      VENUS_RSP_GENERIC answering a successful (status == VENUS_OK)
 *      VENUS_CMD_BLOB_SYNC request with VENUS_BLOB_SYNC_FLAG_DIRTY_RANGE;
 *    - sizeof(struct venus_cmd_blob_sync) or sizeof(struct venus_cmd_blob_sync)
 *      + sizeof(uint64_t) (optional explicit shm_offset) for
 *      VENUS_CMD_BLOB_SYNC;
 *    - sizeof(struct venus_cmd_submit_cs) + inline_size for SUBMIT_CS;
 *    - sizeof(struct venus_cmd_audio_write) + byte_length for AUDIO_WRITE;
 *    - variable encapsulated RVKS payload (> 0, <= VENUS_MAX_MSG_PAYLOAD,
 *      framed by venus_vk_wire.h in the external renku-venus repository) for
 *      VENUS_CMD_VK_EXEC / VENUS_RSP_VK_EXEC;
 *    - exact sizeof(struct ...) for all other fixed-layout opcodes (when
 *      venus_msg_header.status == VENUS_OK for replies).
 * 3. Fixed-size strings: client_name, device_name, backend_name, driver_name,
 *    igpu_name, and dgpu_name MUST be NUL-terminated within their array bounds;
 *    receivers MUST copy locally and force field[sizeof(field) - 1] = '\0'
 *    before reading. In venus_cmd_ctx_create, name_len MUST be < sizeof(name)
 *    with name[name_len] == '\0' after local copy.
 * 4. SHM (offset, size) & ring bounds: for every region/SHM reference
 *    (venus_channel_slot bar4_offset/shm_size in BAR4 aperture; venus_shm_header
 *    h2g/g2h ring and arena offsets/sizes inside shm_size; blob_create,
 *    blob_sync inside blob size, submit_cs, present_blit, video_session_create,
 *    video_decode), receivers MUST check size <= region_size &&
 *    offset <= region_size - size in 64-bit arithmetic (no wrap-around) within
 *    the caller's arena/slot, and verify unsigned (uint32_t)(head - tail) <=
 *    ring_size on every ring read/write.
 */

/* -------------------------------------------------------------------------- */
/* Portable Wire & API Status Codes (OS-independent across RenkuOS & Linux)   */
/* -------------------------------------------------------------------------- */

#define VENUS_OK			0
#define VENUS_ERR_PERM			(-1)
#define VENUS_ERR_NOENT			(-2)
#define VENUS_ERR_IO			(-5)
#define VENUS_ERR_AGAIN			(-11)
#define VENUS_ERR_NOMEM			(-12)
#define VENUS_ERR_ACCES			(-13)
#define VENUS_ERR_FAULT			(-14)
#define VENUS_ERR_BUSY			(-16)
#define VENUS_ERR_INVALID		(-22)
#define VENUS_ERR_NOSPC			(-28)
#define VENUS_ERR_PIPE			(-32)
#define VENUS_ERR_NAMETOOLONG		(-36)
#define VENUS_ERR_NOSYS			(-38)
#define VENUS_ERR_NOEXEC		(-8)
#define VENUS_ERR_PROTO			(-71)
#define VENUS_ERR_OVERFLOW		(-75)
#define VENUS_ERR_MSGSIZE		(-90)
#define VENUS_ERR_PROTONOSUPPORT	(-93)
#define VENUS_ERR_NOTSUP		(-95)
#define VENUS_ERR_NOBUFS		(-105)
#define VENUS_ERR_TIMEDOUT		(-110)

static inline const char *
venus_strerror(int status)
{
	switch (status) {
		case VENUS_OK: return "OK";
		case VENUS_ERR_PERM: return "operation not permitted";
		case VENUS_ERR_NOENT: return "no such file or entry";
		case VENUS_ERR_IO: return "I/O error";
		case VENUS_ERR_NOEXEC: return "invalid executable format";
		case VENUS_ERR_AGAIN: return "resource temporarily unavailable";
		case VENUS_ERR_NOMEM: return "out of memory";
		case VENUS_ERR_ACCES: return "permission denied";
		case VENUS_ERR_FAULT: return "bad address";
		case VENUS_ERR_BUSY: return "device or resource busy";
		case VENUS_ERR_INVALID: return "invalid argument";
		case VENUS_ERR_NOSPC: return "no space left";
		case VENUS_ERR_PIPE: return "broken pipe";
		case VENUS_ERR_NAMETOOLONG: return "name too long";
		case VENUS_ERR_NOSYS: return "function not implemented";
		case VENUS_ERR_PROTO: return "protocol error";
		case VENUS_ERR_OVERFLOW: return "value overflow";
		case VENUS_ERR_MSGSIZE: return "message too long";
		case VENUS_ERR_PROTONOSUPPORT: return "protocol version not supported";
		case VENUS_ERR_NOTSUP: return "operation not supported";
		case VENUS_ERR_NOBUFS: return "no buffer space available";
		case VENUS_ERR_TIMEDOUT: return "connection timed out";
		default: return "unknown error";
	}
}

/* -------------------------------------------------------------------------- */
/* PCI Device Identity & BAR0 MMIO Register Map                               */
/* -------------------------------------------------------------------------- */

/*
 * Virtual PCI Identity (internal microVM bus only; unassigned device ID
 * 0x5645 "VE" under QEMU/Qumranet vendor space 0x1B36).
 */
#define RENKU_VENUS_PCI_VENDOR_ID	0x1B36U
#define RENKU_VENUS_PCI_DEVICE_ID	0x5645U	/* "VE" */
#define RENKU_VENUS_PCI_SUBSYS_VID	0x1B36U
#define RENKU_VENUS_PCI_SUBSYS_ID	0x0001U
#define RENKU_VENUS_PCI_CLASS_CODE	0x038000U /* Display: Other */
#define RENKU_VENUS_PCI_REVISION	0x01U

#define VENUS_SHM_MAGIC			0x554E4556U	/* LE "VENU" */
#define VENUS_MSG_MAGIC			0x47534D56U	/* LE "VMSG" */
#define VENUS_PROTOCOL_VERSION		1U

#define VENUS_BAR0_SIZE			0x1000U		/* 4 KiB MMIO */
#define VENUS_DEFAULT_SHM_SIZE		((uint64_t)64U * 1024U * 1024U)

/* BAR0 MMIO Register Offsets */
#define VENUS_REG_MAGIC			0x000U	/* R:  VENUS_SHM_MAGIC */
#define VENUS_REG_VERSION		0x004U	/* R:  VENUS_PROTOCOL_VERSION */
#define VENUS_REG_STATUS		0x008U	/* RW: VENUS_STATUS_* */
#define VENUS_REG_FEATURES		0x00CU	/* R:  VENUS_FEAT_* */
#define VENUS_REG_SHM_GPA_LO		0x010U	/* R:  BAR2 GPA [31:0] */
#define VENUS_REG_SHM_GPA_HI		0x014U	/* R:  BAR2 GPA [63:32] */
#define VENUS_REG_SHM_SIZE_LO		0x018U	/* R:  SHM size [31:0] */
#define VENUS_REG_SHM_SIZE_HI		0x01CU	/* R:  SHM size [63:32] */
#define VENUS_REG_DOORBELL_G2H		0x020U	/* W:  Guest -> Host wakeup */
#define VENUS_REG_DOORBELL_H2G_ACK	0x024U	/* W:  Ack H2G IRQ */
#define VENUS_REG_IRQ_STATUS		0x028U	/* R:  Pending IRQ bits */
#define VENUS_REG_IRQ_MASK		0x02CU	/* RW: Enabled IRQ bits */
#define VENUS_REG_BAR4_GPA_LO		0x030U	/* R:  BAR4 client GPA [31:0] */
#define VENUS_REG_BAR4_GPA_HI		0x034U	/* R:  BAR4 client GPA [63:32] */
#define VENUS_REG_BAR4_SIZE_LO		0x038U	/* R:  BAR4 aperture size [31:0] */
#define VENUS_REG_BAR4_SIZE_HI		0x03CU	/* R:  BAR4 aperture size [63:32] */

#define VENUS_STATUS_HOST_READY		(1U << 0)
#define VENUS_STATUS_GUEST_READY	(1U << 1)
#define VENUS_STATUS_ERROR		(1U << 2)
#define VENUS_STATUS_RESET		(1U << 3)
#define VENUS_STATUS_HOST_SHUTDOWN	(1U << 4)
#define VENUS_STATUS_GUEST_BLANKED	(1U << 5)

#define VENUS_IRQ_H2G_RING		(1U << 0)

/* Negotiated Feature Bits */
#define VENUS_FEAT_VIRGL_VENUS		(1U << 0) /* virglrenderer Venus active */
#define VENUS_FEAT_VULKAN_DIRECT	(1U << 1) /* direct Vulkan/lavapipe */
#define VENUS_FEAT_BLOB_ZERO_COPY	(1U << 2) /* zero-copy SHM blobs */
#define VENUS_FEAT_TIMELINE_FENCE	(1U << 3) /* async fence events */
#define VENUS_FEAT_PRESENT_BLIT		(1U << 4) /* Mode-A present blit */
#define VENUS_FEAT_MSI			(1U << 5) /* PCI MSI delivery */
#define VENUS_FEAT_HW_GPU		(1U << 6) /* Physical dGPU/iGPU active */
#define VENUS_FEAT_EXT_MEM_HOST		(1U << 7) /* VK_EXT_external_memory_host */
#define VENUS_FEAT_VK_CS_EXEC		(1U << 8) /* Reverse-Venus Vulkan CS */
#define VENUS_FEAT_KMS_DISPLAY		(1U << 9) /* Mode-B KMS display control */
#define VENUS_FEAT_VRAM_COMPOSITE	(1U << 10) /* Mode-B zero-readback VRAM composite */
#define VENUS_FEAT_SUSPEND_RESUME	(1U << 11) /* Host S3/S0ix quiesce/resume */
#define VENUS_FEAT_MULTI_CLIENT		(1U << 12) /* Per-client isolated SHM channels */
#define VENUS_FEAT_VIDEO_DECODE		(1U << 13) /* VK_KHR_video_decode_queue */
#define VENUS_FEAT_KMS_HOTPLUG		(1U << 14) /* Multi-output KMS & live hotplug */
#define VENUS_FEAT_KMS_COLOR_MGMT	(1U << 15) /* Hardware GAMMA_LUT / CTM / HDR / 10-bit */
#define VENUS_FEAT_HDMI_AUDIO		(1U << 16) /* HDMI / DisplayPort digital audio bridge */
#define VENUS_FEAT_HYBRID_PRIME		(1U << 17) /* Unified hybrid iGPU+dGPU PRIME offload */

/* Multi-Client Channel & BAR4 Aperture Constants */
#define VENUS_MAX_CHANNELS		5U	/* ch 0 = KMS_REALTIME, 1..4 = clients */
#define VENUS_MAX_CLIENT_CHANNELS	(VENUS_MAX_CHANNELS - 1U)
#define VENUS_CLIENT_SLOT_SIZE		((uint64_t)128U * 1024U * 1024U) /* 128 MiB/client */
#define VENUS_CLIENT_RING_SIZE		(64U * 1024U)
#define VENUS_BAR4_APERTURE_SIZE	((uint64_t)512U * 1024U * 1024U) /* 512 MiB */
#define VENUS_CACHELINE_SIZE		64U
#define VENUS_PAGE_SIZE			4096U

/* Channel Priority Classes (requested in VENUS_CTRL_ATTACH_REQ) */
enum venus_channel_class {
	VENUS_CHAN_CLASS_CLIENT_NORMAL	= 0,	/* Isolated per-client BAR4 SHM */
	VENUS_CHAN_CLASS_KMS_REALTIME	= 1,	/* Privileged high-priority KMS/power */
	VENUS_CHAN_CLASS_AUDIO		= 2,	/* Authorized HDMI/DP audio bridge */
};

/* Broker-granted Channel Flags (stored in BAR2 Channel Directory & ATTACH_RSP) */
#define VENUS_CHAN_FLAG_KMS		(1U << 0) /* Authorized for KMS display mutations */
#define VENUS_CHAN_FLAG_PRIVILEGED	(1U << 1) /* Authorized for power state / admin */
#define VENUS_CHAN_FLAG_AUDIO		(1U << 2) /* Authorized for HDMI/DP ALSA audio */

/* Channel Directory Protocol States */
#define VENUS_CHAN_DIR_MAGIC		0x52434452U /* LE "RDCR" */
#define VENUS_CHAN_STATE_FREE		0U
#define VENUS_CHAN_STATE_ACTIVE		1U
#define VENUS_CHAN_STATE_CLOSING	2U

#define VENUS_CHAN_GUEST_DETACHED	0U
#define VENUS_CHAN_GUEST_ATTACHED	1U

/* Default Ring Sizes (must be powers of two, page-aligned) */
#define VENUS_SHM_HEADER_SIZE		4096U
#define VENUS_DEFAULT_RING_SIZE		(256U * 1024U)
#define VENUS_MAX_MSG_PAYLOAD		(60U * 1024U)

/* -------------------------------------------------------------------------- */
/* Shared-Memory Control Page & Channel Directory Layout (4096 bytes)         */
/* -------------------------------------------------------------------------- */
/*
 * Concurrent fields (state, generation, active_mask, g2h_notify_mask, head,
 * tail, waiting, status, completed_fence, seq) MUST use acquire/release atomic
 * loads/stores. H2G/G2H rings store 8-byte-aligned (venus_msg_header + payload)
 * frames indexed modulo ring size (`head - tail <= size`).
 */

struct venus_channel_slot {
	uint32_t host_state;		/* Atomic: VENUS_CHAN_STATE_* (broker writes) */
	uint32_t guest_state;		/* Atomic: VENUS_CHAN_GUEST_* (guestd writes) */
	uint32_t generation;		/* Atomic: incremented on each attach */
	uint32_t guest_gen;		/* Atomic: generation detached by guest */
	uint32_t channel_id;		/* 0..VENUS_MAX_CHANNELS - 1 */
	uint32_t flags;			/* VENUS_CHAN_FLAG_* (broker only) */
	uint64_t bar4_offset;		/* Byte offset inside BAR4 (0 for ch 0) */
	uint64_t shm_size;		/* Channel private SHM size */
	uint64_t shm_gpa;		/* Guest physical address */
	uint32_t peer_pid;		/* Authenticated host PID */
	uint32_t peer_uid;		/* Authenticated host UID */
	uint8_t _pad[8];
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_channel_slot) == VENUS_CACHELINE_SIZE,
	"venus_channel_slot must be 64 bytes");

struct venus_channel_dir {
	uint32_t magic;			/* VENUS_CHAN_DIR_MAGIC */
	uint32_t version;		/* VENUS_PROTOCOL_VERSION */
	uint32_t max_channels;		/* VENUS_MAX_CHANNELS */
	uint32_t active_mask;		/* Atomic: bitmask of active channels */
	uint32_t g2h_notify_mask;	/* Atomic: channels with pending G2H IRQs */
	uint8_t _pad[VENUS_CACHELINE_SIZE - 20];
	struct venus_channel_slot slots[VENUS_MAX_CHANNELS];
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_channel_dir)
	== VENUS_CACHELINE_SIZE + (VENUS_MAX_CHANNELS * VENUS_CACHELINE_SIZE),
	"venus_channel_dir size mismatch");

struct venus_kdl_scanout_info {
	uint32_t seq;			/* Atomic seqlock (odd=updating, even=stable) */
	uint32_t valid;			/* Atomic: 1=active scanout, 0=none */
	uint32_t bar_index;		/* Primary GPU PCI BAR index (0..5) */
	uint32_t width;
	uint32_t height;
	uint32_t stride;		/* Row stride in bytes */
	uint32_t depth;			/* 15, 16, 24, 30, or 32 */
	uint32_t flags;			/* Reserved (0) */
	uint64_t bar_offset;		/* Page-aligned byte offset in PCI BAR */
	uint8_t _pad[24];
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_kdl_scanout_info)
	== VENUS_CACHELINE_SIZE, "venus_kdl_scanout_info must be 64 bytes");

struct venus_shm_header {
	/* Cacheline 0: static layout metadata */
	uint32_t magic;			/* VENUS_SHM_MAGIC */
	uint32_t version;		/* VENUS_PROTOCOL_VERSION */
	uint64_t shm_size;		/* Total BAR2 or slot SHM size */
	uint32_t h2g_offset;		/* Byte offset of H2G ring buffer */
	uint32_t h2g_size;		/* Power-of-two H2G capacity in bytes */
	uint32_t g2h_offset;		/* Byte offset of G2H ring buffer */
	uint32_t g2h_size;		/* Power-of-two G2H capacity in bytes */
	uint64_t arena_offset;		/* Page-aligned data arena byte offset */
	uint64_t arena_size;		/* Data arena byte capacity */
	uint32_t features;		/* VENUS_FEAT_* */
	uint32_t epoch;			/* Incremented on reset */
	uint8_t _pad0[8];

	/* Cachelines 1..4: separated SPSC producer/consumer heads & tails */
	uint32_t h2g_head;		/* Host writes (release) */
	uint32_t host_status;
	uint8_t _pad1[VENUS_CACHELINE_SIZE - 8];

	uint32_t h2g_tail;		/* Guest writes (release) */
	uint32_t guest_waiting;
	uint32_t guest_status;
	uint8_t _pad2[VENUS_CACHELINE_SIZE - 12];

	uint32_t g2h_head;		/* Guest writes (release) */
	uint8_t _pad3[VENUS_CACHELINE_SIZE - 4];

	uint32_t g2h_tail;		/* Host writes (release) */
	uint32_t host_waiting;
	uint8_t _pad4[VENUS_CACHELINE_SIZE - 8];

	/* Cacheline 5: fast-path fence & telemetry counters */
	uint64_t completed_fence;
	uint64_t h2g_doorbells;
	uint64_t g2h_doorbells;
	uint64_t h2g_messages;
	uint64_t g2h_messages;
	uint8_t _pad5[VENUS_CACHELINE_SIZE - 40];

	/* Cacheline 6: advisory SHM coordination slots (host keeps authoritative state privately) */
	uint32_t host_ring_lock;
	uint32_t client_slot_mask;
	uint32_t next_ctx_id;
	uint32_t next_resource_id;
	uint64_t next_request_id;
	uint8_t _pad6[VENUS_CACHELINE_SIZE - 24];

	/* Channel Directory (BAR2 ch0 only) + KDL & heartbeat telemetry */
	struct venus_channel_dir channel_dir;

	uint64_t kms_hotplug_seq;
	uint64_t guest_heartbeat;
	uint8_t _pad_kms[VENUS_CACHELINE_SIZE - 16];

	struct venus_kdl_scanout_info kdl_scanout;

	uint8_t _reserved[VENUS_SHM_HEADER_SIZE - (9U * VENUS_CACHELINE_SIZE)
		- sizeof(struct venus_channel_dir)];
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_shm_header) == VENUS_SHM_HEADER_SIZE,
	"venus_shm_header must be 4096 bytes");

/* -------------------------------------------------------------------------- */
/* Wire Protocol Opcodes                                                      */
/* -------------------------------------------------------------------------- */

enum venus_opcode {
	/* Host -> Guest commands */
	VENUS_CMD_HELLO			= 0x0001,
	VENUS_CMD_GET_CAPSET		= 0x0002,
	VENUS_CMD_CTX_CREATE		= 0x0003,
	VENUS_CMD_CTX_DESTROY		= 0x0004,
	VENUS_CMD_BLOB_CREATE		= 0x0005,
	VENUS_CMD_BLOB_DESTROY		= 0x0006,
	VENUS_CMD_BLOB_ATTACH		= 0x0007,
	VENUS_CMD_BLOB_DETACH		= 0x0008,
	VENUS_CMD_SUBMIT_CS		= 0x0009,
	VENUS_CMD_FENCE_CREATE		= 0x000A,
	VENUS_CMD_PRESENT_BLIT		= 0x000B,
	VENUS_CMD_PING			= 0x000C,
	/* Payload framed by venus_vk_wire.h (external renku-venus repository) */
	VENUS_CMD_VK_EXEC		= 0x000D,
	VENUS_CMD_KMS_GET_CONFIG	= 0x000E,
	VENUS_CMD_KMS_SET_MODE		= 0x000F,
	VENUS_CMD_KMS_PRESENT_FRAME	= 0x0010,
	VENUS_CMD_KMS_SET_CURSOR	= 0x0011,
	VENUS_CMD_POWER_STATE		= 0x0012,
	VENUS_CMD_BLOB_SYNC		= 0x0013,
	VENUS_CMD_BLOB_GET_MAP_INFO	= 0x0014,
	VENUS_CMD_BLOB_EXPORT_SCANOUT	= 0x0015,
	VENUS_CMD_VIDEO_QUERY_CAPS	= 0x0016,
	VENUS_CMD_VIDEO_SESSION_CREATE	= 0x0017,
	VENUS_CMD_VIDEO_DECODE		= 0x0018,
	VENUS_CMD_VIDEO_SESSION_DESTROY	= 0x0019,
	VENUS_CMD_KMS_HOTPLUG_TEST	= 0x001A, /* Loopback-only TDD hotplug trigger */
	VENUS_CMD_KMS_SET_COLOR		= 0x001B, /* Hardware GAMMA_LUT / CTM / HDR / 10-bit */
	VENUS_CMD_AUDIO_QUERY		= 0x001C, /* Query HDMI/DP ALSA audio outputs */
	VENUS_CMD_AUDIO_OPEN		= 0x001D, /* Open PCM playback stream */
	VENUS_CMD_AUDIO_WRITE		= 0x001E, /* Write interleaved PCM frames */
	VENUS_CMD_AUDIO_CLOSE		= 0x001F, /* Close PCM playback stream */
	VENUS_CMD_GPU_POLICY		= 0x0020, /* Query / set hybrid dGPU PRIME policy */
	/* 0x0021..0x0026 reserved */
	VENUS_CMD_BLOB_RELEASE_SCANOUT	= 0x0027, /* Release exported scanout token */
	VENUS_CMD_VIDEO_RELEASE_SCANOUT	= 0x0028, /* Release pinned video decode scanout slot */

	/* Guest -> Host replies & asynchronous events */
	VENUS_RSP_BASE			= 0x8000,
	VENUS_RSP_HELLO			= 0x8001,
	VENUS_RSP_GET_CAPSET		= 0x8002,
	VENUS_RSP_GENERIC		= 0x8003,
	VENUS_RSP_PRESENT_BLIT		= 0x800B,
	VENUS_RSP_PONG			= 0x800C,
	VENUS_RSP_VK_EXEC		= 0x800D,
	VENUS_RSP_KMS_GET_CONFIG	= 0x800E,
	VENUS_RSP_KMS_PRESENT_FRAME	= 0x8010,
	VENUS_RSP_POWER_STATE		= 0x8012,
	VENUS_RSP_BLOB_GET_MAP_INFO	= 0x8014,
	VENUS_RSP_BLOB_EXPORT_SCANOUT	= 0x8015,
	VENUS_RSP_VIDEO_QUERY_CAPS	= 0x8016,
	VENUS_RSP_VIDEO_SESSION_CREATE	= 0x8017,
	VENUS_RSP_VIDEO_DECODE		= 0x8018,
	VENUS_RSP_AUDIO_QUERY		= 0x801C,
	VENUS_RSP_AUDIO_OPEN		= 0x801D,
	VENUS_RSP_AUDIO_WRITE		= 0x801E,
	VENUS_RSP_GPU_POLICY		= 0x8020,

	VENUS_EVT_FENCE_SIGNAL		= 0x9001,
	VENUS_EVT_GUEST_SHUTDOWN	= 0x9002,
	VENUS_EVT_KMS_HOTPLUG		= 0x9003,
};

/* Message Header Flags */
#define VENUS_MSG_FLAG_SYNC		(1U << 0) /* Expect explicit reply */
#define VENUS_MSG_FLAG_FENCE		(1U << 1) /* Signal fence on done */

/* Blob Memory Types (mirrors VIRGL_RENDERER_BLOB_MEM_*) */
#define VENUS_BLOB_MEM_GUEST		0x0001U
#define VENUS_BLOB_MEM_HOST3D		0x0002U
#define VENUS_BLOB_MEM_HOST3D_GUEST	0x0003U

/* Blob Usage Flags (mirrors VIRGL_RENDERER_BLOB_FLAG_*) */
#define VENUS_BLOB_FLAG_MAPPABLE	(1U << 0)
#define VENUS_BLOB_FLAG_SHAREABLE	(1U << 1)
#define VENUS_BLOB_FLAG_CROSS_DEVICE	(1U << 2)
/* Host-private flag: back HOST3D blob in host RAM + BAR4 bounce sync */
#define VENUS_BLOB_FLAG_HOST_SHADOW	(1U << 16)

/* Pixel Formats for Mode-A Present Blit */
#define VENUS_PIXEL_FORMAT_BGRA8888	1U	/* Native Haiku B_RGBA32 */
#define VENUS_PIXEL_FORMAT_RGBA8888	2U

/*
 * Capset IDs & Blob Constants: numeric wire IDs match virglrenderer ABI
 * (VIRGL_RENDERER_CAPSET_VENUS = 4, VIRGL_RENDERER_BLOB_MEM_* = 1..3,
 * VIRGL_RENDERER_BLOB_FLAG_* = 1U<<0..2) for 1:1 guest daemon passthrough.
 */
#define VENUS_CAPSET_ID_VENUS		4U

/* -------------------------------------------------------------------------- */
/* Common Message Frame Header (32 bytes)                                     */
/* -------------------------------------------------------------------------- */

struct venus_msg_header {
	uint32_t magic;		/* VENUS_MSG_MAGIC */
	uint32_t opcode;	/* enum venus_opcode */
	uint32_t flags;		/* VENUS_MSG_FLAG_* */
	uint32_t payload_size;	/* Bytes after header (<= VENUS_MAX_MSG_PAYLOAD) */
	uint64_t request_id;	/* Host-assigned correlation ID */
	uint32_t ctx_id;	/* Virgl/Venus context ID (0 = global) */
	int32_t status;		/* VENUS_OK (0) or negative VENUS_ERR_* code */
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_msg_header) == 32,
	"venus_msg_header must be 32 bytes");

/* -------------------------------------------------------------------------- */
/* Command & Reply Payloads                                                   */
/* -------------------------------------------------------------------------- */

struct venus_cmd_hello {
	uint32_t protocol_version;
	uint32_t client_features;
	char client_name[64];	/* NUL-terminated within array bounds */
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_cmd_hello) == 72,
	"venus_cmd_hello size mismatch");

struct venus_rsp_hello {
	uint32_t protocol_version;
	uint32_t server_features;
	uint32_t max_contexts;
	uint32_t vk_api_version;
	uint32_t vk_driver_version;
	uint32_t vk_vendor_id;
	uint32_t vk_device_id;
	uint32_t vk_device_type;
	char device_name[128];	/* NUL-terminated within array bounds */
	char backend_name[32];	/* NUL-terminated within array bounds */
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_rsp_hello) == 192,
	"venus_rsp_hello size mismatch");

struct venus_cmd_get_capset {
	uint32_t capset_id;
	uint32_t capset_version;
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_cmd_get_capset) == 8,
	"venus_cmd_get_capset size mismatch");

#define VENUS_CAPSET_MAX_DATA	1024U

struct venus_rsp_get_capset {
	uint32_t capset_id;
	uint32_t capset_version;
	uint32_t data_size;	/* <= VENUS_CAPSET_MAX_DATA */
	uint32_t reserved;
	uint8_t data[VENUS_CAPSET_MAX_DATA];
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_rsp_get_capset) == 1040,
	"venus_rsp_get_capset size mismatch");

/* Context Creation Flags (venus_cmd_ctx_create.flags) */
#define VENUS_CTX_FLAG_VIRGL_VENUS	(1U << 0) /* Route ctx/blobs/CS to virglrenderer Venus */

struct venus_cmd_ctx_create {
	uint32_t ctx_id;
	uint32_t capset_id;
	uint32_t flags;
	uint32_t name_len;	/* Validated < sizeof(name) with NUL at name_len */
	char name[64];		/* NUL-terminated within array bounds */
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_cmd_ctx_create) == 80,
	"venus_cmd_ctx_create size mismatch");

struct venus_cmd_ctx_destroy {
	uint32_t ctx_id;
	uint32_t reserved;
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_cmd_ctx_destroy) == 8,
	"venus_cmd_ctx_destroy size mismatch");

struct venus_cmd_blob_create {
	uint32_t resource_id;
	uint32_t blob_mem;	/* VENUS_BLOB_MEM_* */
	uint32_t blob_flags;	/* VENUS_BLOB_FLAG_* */
	uint32_t reserved;
	uint64_t blob_id;	/* Venus blob ID (0 for guest shmem) */
	uint64_t shm_offset;	/* Arena-bounded offset in channel SHM */
	uint64_t size;		/* Byte size (page-aligned, overflow-checked) */
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_cmd_blob_create) == 40,
	"venus_cmd_blob_create size mismatch");

struct venus_cmd_blob_op {
	uint32_t resource_id;
	uint32_t reserved;
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_cmd_blob_op) == 8,
	"venus_cmd_blob_op size mismatch");

#define VENUS_BLOB_SYNC_TO_DEVICE	1U
#define VENUS_BLOB_SYNC_FROM_DEVICE	2U
/* Optional bit in venus_cmd_blob_sync.direction requesting a
 * struct venus_rsp_blob_sync_dirty_range [dirty_start, dirty_end] reply in a
 * successful VENUS_RSP_GENERIC payload. */
#define VENUS_BLOB_SYNC_FLAG_DIRTY_RANGE	(1U << 16)

#define VENUS_MAP_CACHE_NONE		0U
#define VENUS_MAP_CACHE_CACHED		1U
#define VENUS_MAP_CACHE_UNCACHED	2U
#define VENUS_MAP_CACHE_WC		3U

struct venus_cmd_blob_sync {
	uint32_t resource_id;
	uint32_t direction;	/* VENUS_BLOB_SYNC_{TO,FROM}_DEVICE */
	uint64_t offset;	/* Byte offset inside blob */
	uint64_t size;		/* Byte length to sync */
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_cmd_blob_sync) == 24,
	"venus_cmd_blob_sync size mismatch");

struct venus_rsp_blob_sync_dirty_range {
	uint64_t dirty_start;
	uint64_t dirty_end;
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_rsp_blob_sync_dirty_range) == 16,
	"venus_rsp_blob_sync_dirty_range size mismatch");

struct venus_rsp_blob_map_info {
	uint32_t resource_id;
	uint32_t map_info;	/* VENUS_MAP_CACHE_* */
	uint64_t mapped_size;	/* 0 if unmapped */
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_rsp_blob_map_info) == 16,
	"venus_rsp_blob_map_info size mismatch");

/*
 * Scanout Token Lifetime & Ownership:
 * - Tokens exported by VENUS_CMD_BLOB_EXPORT_SCANOUT stay valid until
 *   VENUS_CMD_BLOB_RELEASE_SCANOUT, re-export, VENUS_CMD_BLOB_DESTROY, or
 *   owning channel close.
 * - Tokens returned by VENUS_CMD_VIDEO_DECODE (FLAG_EXPORT_SCANOUT) come from
 *   a bounded per-session pool of VENUS_VIDEO_SCANOUT_SLOTS entries. Each
 *   returned scanout_token remains pinned (un-overwritable) until explicitly
 *   released via VENUS_CMD_VIDEO_RELEASE_SCANOUT (after scanout retirement),
 *   resolution/format change, VENUS_CMD_VIDEO_SESSION_DESTROY, or channel
 *   detach. If all pool slots are pinned, decode leaves scanout_token == 0 and
 *   delivers the CPU SHM frame without clobbering an active slot.
 */
struct venus_cmd_blob_export_scanout {
	uint32_t resource_id;
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	uint32_t drm_format;
	uint32_t flags;
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_cmd_blob_export_scanout) == 24,
	"venus_cmd_blob_export_scanout size mismatch");

struct venus_rsp_blob_export_scanout {
	uint32_t resource_id;
	uint32_t scanout_token;
	uint32_t fd_type;	/* 1=DMABUF, 2=OPAQUE, 3=SHM */
	uint32_t reserved;
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_rsp_blob_export_scanout) == 16,
	"venus_rsp_blob_export_scanout size mismatch");

struct venus_cmd_blob_release_scanout {
	uint32_t resource_id;
	uint32_t scanout_token;	/* 0 = release any token bound to resource_id */
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_cmd_blob_release_scanout) == 8,
	"venus_cmd_blob_release_scanout size mismatch");

/*
 * Submit a Venus command stream.
 * If inline_size > 0, payload_size MUST equal sizeof(*cmd) + inline_size
 * (<= VENUS_MAX_MSG_PAYLOAD) and cs_size MUST equal inline_size; bytes follow
 * immediately. Otherwise (cs_shm_offset, cs_size > 0) MUST fit inside the
 * caller's channel SHM arena (overflow-checked).
 */
struct venus_cmd_submit_cs {
	uint32_t cs_resource_id;
	uint32_t ring_idx;
	uint64_t cs_shm_offset;
	uint32_t cs_size;
	uint32_t inline_size;
	uint64_t fence_id;	/* Non-zero to create/signal fence */
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_cmd_submit_cs) == 32,
	"venus_cmd_submit_cs size mismatch");

struct venus_cmd_fence_create {
	uint64_t fence_id;
	uint32_t ring_idx;
	uint32_t flags;
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_cmd_fence_create) == 16,
	"venus_cmd_fence_create size mismatch");

/*
 * Mode-A present blit / Milestone 1 test render:
 * Renders or blits a frame into the shared-memory framebuffer at dst_shm_offset
 * (dst_shm_offset + stride * height bounded inside caller's SHM arena).
 */
struct venus_cmd_present_blit {
	uint32_t src_resource_id; /* 0 = built-in Vulkan/lavapipe test scene */
	uint32_t dst_resource_id;
	uint64_t dst_shm_offset;
	uint32_t width;
	uint32_t height;
	uint32_t stride;	/* bytes per row (>= width * 4) */
	uint32_t format;	/* VENUS_PIXEL_FORMAT_* */
	uint32_t frame_index;
	uint32_t flags;
	uint64_t fence_id;
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_cmd_present_blit) == 48,
	"venus_cmd_present_blit size mismatch");

struct venus_rsp_present_blit {
	uint32_t frame_index;
	uint32_t pixel_crc32;
	uint64_t render_time_ns;
	uint32_t width;
	uint32_t height;
	uint32_t used_vulkan;	/* 1 if rendered via real Vulkan/lavapipe */
	uint32_t reserved;
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_rsp_present_blit) == 32,
	"venus_rsp_present_blit size mismatch");

struct venus_evt_fence_signal {
	uint64_t fence_id;
	uint32_t ring_idx;
	uint32_t flags;
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_evt_fence_signal) == 16,
	"venus_evt_fence_signal size mismatch");

/* -------------------------------------------------------------------------- */
/* Hardware Video Decode Bridge (VA-API in Guest -> RenkuOS Host)             */
/* -------------------------------------------------------------------------- */

enum venus_video_codec {
	VENUS_VIDEO_CODEC_H264		= 1,
	VENUS_VIDEO_CODEC_HEVC		= 2,
	VENUS_VIDEO_CODEC_VP9		= 3,
	VENUS_VIDEO_CODEC_AV1		= 4,
	VENUS_VIDEO_CODEC_MPEG2		= 5,
	VENUS_VIDEO_CODEC_VC1		= 6,
};

#define VENUS_VIDEO_CODEC_BIT(c)	(1U << (uint32_t)(c))

enum venus_video_pixfmt {
	VENUS_VIDEO_PIXFMT_NV12		= 1,	/* Y (w*h) + interleaved UV (w*h/2) */
	VENUS_VIDEO_PIXFMT_BGRA32	= 2,	/* Packed BGRA8888 (Haiku B_RGB32) */
};

#define VENUS_VIDEO_DECODE_FLAG_FLUSH		(1U << 0) /* EOF drain */
#define VENUS_VIDEO_DECODE_FLAG_RESET		(1U << 1) /* Seek flush/reset */
#define VENUS_VIDEO_DECODE_FLAG_EXPORT_SCANOUT	(1U << 2) /* Export Mode-B token */

enum venus_video_decode_status {
	VENUS_VIDEO_STATUS_FRAME_READY		= 0,
	VENUS_VIDEO_STATUS_NEED_MORE_DATA	= 1,
	VENUS_VIDEO_STATUS_EOF			= 2,
};

/*
 * Bounded against the 128 MiB BAR4 client slot (47.5 MiB 8K NV12 and 31.6 MiB
 * 4K BGRA32 fit inside 64 MiB leaving >= 64 MiB for rings/bitstream/blobs).
 * Requests/frames exceeding VENUS_VIDEO_MAX_FRAME_BYTES or out_shm_size fail
 * cleanly with VENUS_ERR_MSGSIZE (or VENUS_ERR_INVALID for bad SHM bounds).
 */
#define VENUS_VIDEO_MAX_DIMENSION	8192U
#define VENUS_VIDEO_MAX_FRAME_BYTES	(64U * 1024U * 1024U)
#define VENUS_VIDEO_MAX_EXTRADATA	65536U
#define VENUS_VIDEO_MAX_PACKET_SIZE	(16U * 1024U * 1024U)
#define VENUS_VIDEO_SCANOUT_SLOTS	4U

struct venus_rsp_video_query_caps {
	uint32_t hw_backend;	/* 0 = none/SW test, 1 = Linux VA-API */
	uint32_t codec_mask;	/* Bitmask of VENUS_VIDEO_CODEC_BIT(...) */
	uint32_t max_width;
	uint32_t max_height;
	uint32_t pixfmt_mask;	/* Bitmask of (1U << VENUS_VIDEO_PIXFMT_*) */
	uint32_t flags;		/* Bit 0: Mode-B scanout export supported */
	char driver_name[40];	/* NUL-terminated VA-API vendor string */
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_rsp_video_query_caps) == 64,
	"venus_rsp_video_query_caps size mismatch");

struct venus_cmd_video_session_create {
	uint32_t codec;			/* enum venus_video_codec */
	uint32_t width;
	uint32_t height;
	uint32_t out_pixfmt;		/* enum venus_video_pixfmt */
	uint64_t extradata_shm_offset;	/* Client BAR4 SHM offset (0 if none) */
	uint32_t extradata_size;	/* Bytes (<= VENUS_VIDEO_MAX_EXTRADATA) */
	uint32_t flags;			/* Reserved (0) */
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_cmd_video_session_create) == 32,
	"venus_cmd_video_session_create size mismatch");

struct venus_rsp_video_session_create {
	uint32_t session_id;
	uint32_t hw_active;	/* 1 if hardware VA-API active, 0 if SW test */
	uint32_t out_pixfmt;
	uint32_t reserved;
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_rsp_video_session_create) == 16,
	"venus_rsp_video_session_create size mismatch");

struct venus_cmd_video_decode {
	uint32_t session_id;
	uint32_t flags;			/* VENUS_VIDEO_DECODE_FLAG_* */
	uint64_t bitstream_shm_offset;	/* Client BAR4 SHM offset */
	uint32_t bitstream_size;	/* <= VENUS_VIDEO_MAX_PACKET_SIZE */
	uint32_t out_pixfmt;		/* 0 = session default, or override */
	int64_t pts;			/* Presentation timestamp (microseconds) */
	uint64_t out_shm_offset;	/* Client BAR4 SHM offset for decoded frame */
	uint64_t out_shm_size;		/* Output capacity (<= VENUS_VIDEO_MAX_FRAME_BYTES) */
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_cmd_video_decode) == 48,
	"venus_cmd_video_decode size mismatch");

struct venus_rsp_video_decode {
	uint32_t decode_status;		/* enum venus_video_decode_status */
	uint32_t width;			/* Decoded frame width */
	uint32_t height;		/* Decoded frame height */
	uint32_t stride;		/* Y/BGRA row stride in bytes */
	uint32_t uv_offset;		/* Byte offset to UV plane (NV12 only) */
	uint32_t uv_stride;		/* UV row stride in bytes (NV12 only) */
	uint32_t out_pixfmt;		/* enum venus_video_pixfmt */
	uint32_t scanout_token;		/* Pinned slot token if EXPORT_SCANOUT */
	int64_t pts;			/* Reordered output frame PTS */
	uint32_t frame_bytes;		/* Bytes written (<= request out_shm_size) */
	uint32_t interlaced;		/* 1 if interlaced frame */
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_rsp_video_decode) == 48,
	"venus_rsp_video_decode size mismatch");

struct venus_cmd_video_session_destroy {
	uint32_t session_id;
	uint32_t reserved;
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_cmd_video_session_destroy) == 8,
	"venus_cmd_video_session_destroy size mismatch");

struct venus_cmd_video_release_scanout {
	uint32_t session_id;
	uint32_t scanout_token;	/* 0 = release all tokens in session */
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_cmd_video_release_scanout) == 8,
	"venus_cmd_video_release_scanout size mismatch");

/* -------------------------------------------------------------------------- */
/* Hybrid Multi-GPU PRIME Offload & Battery-Aware dGPU Policy                 */
/* -------------------------------------------------------------------------- */

struct venus_cmd_gpu_policy {
	uint32_t action;	/* enum venus_gpu_policy_action (0=QUERY, 1=SET) */
	uint32_t policy;	/* enum venus_dgpu_policy (0=AUTO, 1=ON, 2=OFF) */
	uint32_t on_ac;		/* 1 = AC online, 0 = battery */
	uint32_t reserved;
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_cmd_gpu_policy) == 16,
	"venus_cmd_gpu_policy size mismatch");

struct venus_rsp_gpu_policy {
	uint32_t has_igpu;		/* 1 if iGPU present inside microVM */
	uint32_t has_dgpu;		/* 1 if dGPU present inside microVM */
	uint32_t dgpu_active;		/* 1 if PRIME offload to dGPU is active */
	uint32_t policy;		/* Current active venus_dgpu_policy */
	uint32_t on_ac;			/* Last reported AC power state */
	uint32_t dgpu_runtime_pm;	/* 1 if dGPU PCI runtime PM is auto/D3cold */
	char igpu_name[64];		/* NUL-terminated within array bounds */
	char dgpu_name[64];		/* NUL-terminated within array bounds */
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_rsp_gpu_policy) == 152,
	"venus_rsp_gpu_policy size mismatch");

/* -------------------------------------------------------------------------- */
/* Host Control Socket Handshake (RenkuOS client <-> gpu_microvm / guestd)    */
/* -------------------------------------------------------------------------- */

#define VENUS_CTRL_RUNTIME_DIR		"/var/run/venus"
#define VENUS_CTRL_DEFAULT_SOCKET	"/var/run/venus/renku-venus.sock"
#define VENUS_CTRL_BOOT_MARKER		"/var/run/venus/renku-venus.booting"
#define VENUS_CTRL_PID_FILE		"/var/run/venus/gpu_microvm.pid"
#define VENUS_CTRL_SHM_XFER_NAME	"venus_shm_xfer"
#define VENUS_CTRL_MAGIC		0x52564354U	/* LE "TCVR" */

enum venus_ctrl_msg_type {
	VENUS_CTRL_ATTACH_REQ	= 1,
	VENUS_CTRL_ATTACH_RSP	= 2,
	VENUS_CTRL_KICK_GUEST	= 3,	/* Host client -> VMM: inject IRQ */
	VENUS_CTRL_GUEST_EVENT	= 4,	/* VMM -> Host client: guest kicked */
};

struct venus_ctrl_msg {
	uint32_t magic;		/* VENUS_CTRL_MAGIC */
	uint32_t type;		/* enum venus_ctrl_msg_type */
	int32_t status;		/* RSP: VENUS_OK (0) or negative VENUS_ERR_* */
	int32_t area_id;	/* RSP: Haiku area_id (or -1 on POSIX SCM_RIGHTS) */
	uint64_t shm_size;	/* RSP: Private channel SHM size */
	uint64_t shm_gpa;	/* RSP: Guest physical address of channel SHM */
	uint32_t channel_id;	/* RSP/KICK/EVT: Assigned channel ID (0..4) */
	uint32_t channel_class;	/* REQ: enum venus_channel_class; RSP: VENUS_CHAN_FLAG_* */
};
_VENUS_PROTO_ASSERT(sizeof(struct venus_ctrl_msg) == 40,
	"venus_ctrl_msg must be 40 bytes");

#ifdef __cplusplus
}
#endif

#endif /* _RENKU_VENUS_PROTOCOL_H_ */
