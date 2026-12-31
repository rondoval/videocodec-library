/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * hvs_private.h - what the source files of hvs.codec share
 * (docs/architecture.md, "hvs.codec"):
 *
 *   hvs_lib.c      the library: init, open, close, expunge
 *   hvs_backend.c  the entry points of the backend ABI
 *   hvs_codecs.c   the codec table
 *   hvs_session.c  the sessions and their frames
 *   hvs_place.c    a session's pictures and their place, as the display takes them
 *
 * The HVS (hardware video scaler) is the part of a Raspberry Pi that composes
 * the display's picture from planes.  VideoCore.card writes its display
 * list and lends two planes over the screen through videoplane.resource
 * (resources/videoplane.h).  A presenter session is one of them.
 */
#ifndef HVS_PRIVATE_H
#define HVS_PRIVATE_H

#include <exec/libraries.h>
#include <exec/lists.h>
#include <exec/semaphores.h>
#include <exec/tasks.h>

#include <bits.h>
#include <debug.h>
#include <dma_mem.h>
#include <libraries/videocodec_backend.h>
#include <picture_layout.h>
#include <resources/videoplane.h>
#include <types.h>

#if defined(__INTELLISENSE__)
#define asm(x)
#define __attribute__(x)
#endif

/* These are overridden by cmake */
#ifndef LIBRARY_NAME
#define LIBRARY_NAME "hvs.codec"
#endif
/* The version comes from CMake (the component's one version, root CMakeLists.txt); an editor's parser gets placeholders. */
#if !defined(LIBRARY_VERSION) || !defined(LIBRARY_REVISION) || !defined(LIBRARY_IDSTRING)
#ifdef __INTELLISENSE__
#ifndef LIBRARY_VERSION
#define LIBRARY_VERSION 0
#endif
#ifndef LIBRARY_REVISION
#define LIBRARY_REVISION 0
#endif
#ifndef LIBRARY_IDSTRING
#define LIBRARY_IDSTRING "hvs.codec"
#endif
#else
#error "LIBRARY_VERSION, LIBRARY_REVISION and LIBRARY_IDSTRING are set by CMake"
#endif
#endif
#ifndef LIBRARY_PRIORITY
#define LIBRARY_PRIORITY 0
#endif

#define HVS_FRAMES_MAX 32u    /* the most frames of a session: a decoder has up to 32 */
#define HVS_OWN_ALIGN 4096u   /* a frame of the backend's own starts on a page */
#define HVS_ALPHA_OPAQUE 255u /* VPConfig.Alpha: all of the plane is seen */
#define HVS_COLUMNS10_ALIGN 32u /* a 10-bit column picture starts on a multiple of this many bytes (resources/videoplane.h) */

/* The state of a frame, which also says who may use it */
enum hvs_frame_state
{
	HVS_FRAME_UNUSED,  /* the slot holds no frame */
	HVS_FRAME_CLIENT,  /* the client has the frame */
	HVS_FRAME_READY,   /* the next poll returns it: a frame of the backend's own never used, or an end mark */
	HVS_FRAME_DISPLAY, /* the display has it, from VP_QueueFrame() until VP_ReapFrame() names it */
};

/* A frame.  The part that the client uses must come first. */
struct hvs_frame
{
	struct VCFrame frame;
	UBYTE state; /* enum hvs_frame_state */
	BOOL owned;  /* the backend allocated the memory */
};

struct HvsBase;

/* A presenter session: one plane of the display */
struct hvs_session
{
	struct MinNode node;      /* in HvsBase.sessions; its address is the client's handle */
	struct HvsBase *base;
	APTR plane;               /* videoplane.resource's */
	APTR screen_memory;       /* the memory of the screen's bitmap, by which the resource knows the screen */
	u32 screen_width, screen_height;
	ULONG format;             /* VCF_* of the pictures */
	struct vc_geometry input; /* the layout of a frame */
	struct VPConfig config;   /* the pictures and their place, as the resource takes them */
	BOOL end_pending;         /* the end mark came: the next poll without a frame to return tells it */
	BOOL cached;              /* the 68k writes the imported frames too (VCA_InputCached): written back before each is shown */
	struct hvs_frame frames[HVS_FRAMES_MAX];
};

struct HvsBase
{
	struct Library lib;
	ULONG segList;                 /* returned at expunge */
	struct ExecBase *SysBase;
	APTR VideoPlaneBase;           /* videoplane.resource, or NULL: the codec table is empty */
	struct Library *P96Base;       /* Picasso96API.library, open from the first session until VCB_Idle() */
	struct VPInfo display;         /* what the planes take */
	struct dma_mem_ctx ram;        /* the Pi's RAM the display reads: where the backend's own frames go */
	struct dma_pool *pool;         /* made for the first frame of the backend's own */
	struct SignalSemaphore lock;   /* guards everything below and the sessions */
	struct MinList sessions;
	ULONG session_count;
	ULONG shown;                   /* counters (VCB_GetInfo()): pictures given to the display */
	ULONG refused;                 /* pictures the display refused */
};

/* hvs_codecs.c */
ULONG hvs_formats_read(const struct HvsBase *base);
ULONG codec_count(const struct HvsBase *base);
LONG codec_query(const struct HvsBase *base, ULONG index, struct VCCodecInfo *info);

/* hvs_place.c */
ULONG place_format(ULONG format);
LONG place_config(struct hvs_session *session, const struct VCSessionParams *params);
LONG place_change(struct hvs_session *session, const struct VCSessionParams *changes);

/* hvs_session.c */
struct hvs_session *session_lookup(struct HvsBase *base, APTR handle);
struct hvs_session *session_open(struct HvsBase *base, const struct VCSessionParams *params, LONG *error);
void session_close(struct hvs_session *session);
struct VCFrame *session_import_frame(struct hvs_session *session, ULONG side, APTR data);
LONG session_send_frame(struct hvs_session *session, struct VCFrame *frame);
BOOL session_poll(struct hvs_session *session, struct VCItem *item);
LONG session_flush(struct hvs_session *session);
LONG session_set_attrs(struct hvs_session *session, const struct VCSessionParams *changes);
void hvs_idle(struct HvsBase *base);

/* The backend ABI (videocodec_backend.sfd) */
LONG VCB_GetInfo(struct VCInfo *info asm("a0"), struct HvsBase *base asm("a6"));
LONG VCB_QueryCodec(ULONG index asm("d0"), struct VCCodecInfo *info asm("a0"), struct HvsBase *base asm("a6"));
APTR VCB_OpenSession(struct VCSessionParams *params asm("a0"), LONG *error asm("a1"), struct HvsBase *base asm("a6"));
VOID VCB_CloseSession(APTR handle asm("a0"), struct HvsBase *base asm("a6"));
struct VCPacket *VCB_ImportPacket(APTR handle asm("a0"), ULONG side asm("d0"), APTR data asm("a1"), ULONG capacity asm("d1"),
                                  struct HvsBase *base asm("a6"));
struct VCFrame *VCB_ImportFrame(APTR handle asm("a0"), ULONG side asm("d0"), APTR data asm("a1"), struct HvsBase *base asm("a6"));
LONG VCB_SendPacket(APTR handle asm("a0"), struct VCPacket *packet asm("a1"), struct HvsBase *base asm("a6"));
LONG VCB_SendFrame(APTR handle asm("a0"), struct VCFrame *frame asm("a1"), struct HvsBase *base asm("a6"));
LONG VCB_Poll(APTR handle asm("a0"), struct VCItem *item asm("a1"), struct HvsBase *base asm("a6"));
VOID VCB_ReleaseFrame(APTR handle asm("a0"), struct VCFrame *frame asm("a1"), struct HvsBase *base asm("a6"));
VOID VCB_ReleasePacket(APTR handle asm("a0"), struct VCPacket *packet asm("a1"), struct HvsBase *base asm("a6"));
LONG VCB_Flush(APTR handle asm("a0"), struct HvsBase *base asm("a6"));
LONG VCB_SetAttrs(APTR handle asm("a0"), struct VCSessionParams *params asm("a1"), struct HvsBase *base asm("a6"));
LONG VCB_Image(struct VCImageParams *params asm("a0"), struct HvsBase *base asm("a6"));
VOID VCB_Idle(struct HvsBase *base asm("a6"));
struct VCFrame *VCB_OutputFrame(APTR handle asm("a0"), ULONG index asm("d0"), struct HvsBase *base asm("a6"));

#endif /* HVS_PRIVATE_H */
