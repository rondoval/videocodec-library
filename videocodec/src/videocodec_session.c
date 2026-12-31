/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * videocodec_session.c - tags to parameters, a session's backend, and the
 * calls that go straight through to it.
 *
 * The frontend parses every tag list (backends never see one) into a
 * struct VCSessionParams, plus the call's other arguments.  A
 * session is a small record naming its backend and the backend's handle;
 * every other call checks the record and forwards to the backend, or to
 * the chain (videocodec_chain.c) when a converter stands behind a decoder.
 */
#include <exec/memory.h>

#include <memory.h>
#include <strutil.h>

#include <videocodec_private.h>

/* ---- tags --------------------------------------------------------------------------- */

/**
 * set_rect() - Copy a rectangle tag into the parameters.
 * @rect:  the parameters' rectangle
 * @have:  the parameters' flag saying the rectangle was given
 * @value: the tag's value, a struct VCRect pointer; NULL clears it
 */
static void set_rect(struct VCRect *rect, ULONG *have, ULONG value)
{
	if (value != 0)
		*rect = *(const struct VCRect *)value;
	*have = value != 0;
}

/**
 * presenter_tag() - Store one of a presenter's own tags in the parameters.
 * @params: the parameters
 * @tag:    the tag
 * @value:  its value
 *
 * The screen, the layer and who writes the imported frames are read by the
 * open only.  Any other tag is ignored.
 */
static void presenter_tag(struct VCSessionParams *params, Tag tag, ULONG value)
{
	if (tag == VCA_Screen)
		params->Screen = (APTR)value;
	else if (tag == VCA_Layer)
		params->Layer = value;
	else if (tag == VCA_InputCached)
		params->InputCached = value;
}

/**
 * session_tag() - Store one session tag in the parameters.
 * @params: the parameters
 * @tag:    the tag
 * @value:  its value
 *
 * Tags a running session can take (the output geometry, the bit rate, a
 * key-frame request, what a decoder may skip, the part a presenter shows) also set their VCSPF_* bit in
 * @params->Changed.  Any
 * other tag is ignored, as tag lists allow: VCA_Backend, VCA_ErrorPtr and the
 * names (names_tell()) are the open's own, the codec configuration
 * session_parse()'s.
 */
static void session_tag(struct VCSessionParams *params, Tag tag, ULONG value)
{
	switch (tag)
	{
	/* every session */
	case VCA_Codec:
		params->Codec = value;
		break;
	case VCA_Kind:
		params->Kind = value;
		break;
	case VCA_CodecTag:
		params->CodecTag = value;
		break;
	case VCA_SigTask:
		params->SigTask = (struct Task *)value;
		break;
	case VCA_SigMask:
		params->SigMask = value;
		break;

	/* input pictures */
	case VCA_Width:
		params->Width = value;
		break;
	case VCA_Height:
		params->Height = value;
		break;
	case VCA_InputFormat:
		params->InputFormat = value;
		break;
	case VCA_InputPitch:
		params->InputPitch = value;
		break;
	case VCA_SourceRect:
		set_rect(&params->SourceRect, &params->HaveSourceRect, value);
		params->Changed |= VCSPF_SourceRect;
		break;

	/* output pictures: changeable while running */
	case VCA_OutputFormat:
		params->OutputFormat = value;
		params->Changed |= VCSPF_OutputGeometry;
		break;
	case VCA_OutputWidth:
		params->OutputWidth = value;
		params->Changed |= VCSPF_OutputGeometry;
		break;
	case VCA_OutputHeight:
		params->OutputHeight = value;
		params->Changed |= VCSPF_OutputGeometry;
		break;
	case VCA_OutputPitch:
		params->OutputPitch = value;
		params->Changed |= VCSPF_OutputGeometry;
		break;
	case VCA_DestRect:
		set_rect(&params->DestRect, &params->HaveDestRect, value);
		params->Changed |= VCSPF_OutputGeometry;
		break;
	case VCA_KeepAspect:
		params->KeepAspect = value != 0;
		params->Changed |= VCSPF_OutputGeometry;
		break;

	/* buffers */
	case VCA_InputCount:
		params->InputCount = value;
		break;
	case VCA_InputSize:
		params->InputSize = value;
		break;
	case VCA_OutputCount:
		params->OutputCount = value;
		break;
	case VCA_OutputSize:
		params->OutputSize = value;
		break;

	/* decoder; what it may leave out also while running */
	case VCA_Framed:
		params->Framed = value != 0;
		break;
	case VCA_Skip:
		params->Skip = value;
		params->Changed |= VCSPF_Skip;
		break;

	/* encoder; the bit rate and a key-frame request also while running */
	case VCA_FrameRateNum:
		params->FrameRate.Num = (LONG)value;
		break;
	case VCA_FrameRateDen:
		params->FrameRate.Den = (LONG)value;
		break;
	case VCA_Bitrate:
		params->Bitrate = value;
		params->Changed |= VCSPF_Bitrate;
		break;
	case VCA_RateControl:
		params->RateControl = value;
		break;
	case VCA_KeyInterval:
		params->KeyInterval = value;
		break;
	case VCA_Profile:
		params->Profile = value;
		break;
	case VCA_Level:
		params->Level = value;
		break;
	case VCA_Quality:
		params->Quality = value;
		break;
	case VCA_ColorSpace:
		params->ColorSpace = value;
		break;
	case VCA_RequestKeyFrame:
		params->RequestKeyFrame = value != 0;
		params->Changed |= VCSPF_RequestKeyFrame;
		break;
	default:
		presenter_tag(params, tag, value);
		break;
	}
}

/**
 * session_parse() - A session's tag list into its parameters.
 * @base:   the library base (utility.library walks the list)
 * @tags:   the caller's list
 * @params: the parameters, cleared by the caller with Size set
 * @open:   TRUE for a session open: every tag counts, Changed is cleared and
 *          the result is checked; FALSE for a running session (VC_SetAttrsTagList())
 *
 * The codec configuration (VCA_Extradata, VCA_ExtradataSize: a pointer and
 * its length, in any order) goes into @params as the caller gave it: the
 * backend reads it during the open only.
 *
 * Return: 0, or VCERR_BADPARAM at an open for a missing codec or kind, or a
 * signal task without a mask.
 */
static LONG session_parse(struct VideoCodecBase *base, struct TagItem *tags, struct VCSessionParams *params, BOOL open)
{
	struct Library *UtilityBase = base->UtilityBase;
	struct TagItem *state = tags, *tag;
	while ((tag = NextTagItem(&state)) != NULL) /* follows TAG_MORE, skips TAG_IGNORE and TAG_SKIP */
		session_tag(params, tag->ti_Tag, tag->ti_Data);

	CONST_APTR extradata = (CONST_APTR)GetTagData(VCA_Extradata, 0, tags);
	ULONG extradata_size = GetTagData(VCA_ExtradataSize, 0, tags);
	if (extradata != NULL && extradata_size != 0)
	{
		params->Extradata = extradata;
		params->ExtradataSize = extradata_size;
	}
	LONG err = 0;
	if (open)
	{
		params->Changed = 0;
		if (params->Codec == 0 || params->Kind < VCK_Decoder || params->Kind > VCK_Presenter)
			err = VCERR_BADPARAM;
		if (params->SigTask != NULL && params->SigMask == 0)
			err = VCERR_BADPARAM; /* a task without a mask could never be signalled */
	}
	return err;
}

/* ---- sessions ----------------------------------------------------------------------- */

/**
 * session_choose() - A session's backend, the row that serves it and its chain, if it needs one.
 * @base:         the library base, lock held
 * @session:      the session's record: its backend and chain are set
 * @params:       the client's parameters; with a chain, made the decoder's (chain_open())
 * @backend_name: the backend the client asked for by name, or NULL
 * @wish:         what the open's tags ask of a chain
 * @err:          where the error goes: 0, VCERR_NOBACKEND, or chain_open()'s
 */
static void session_choose(struct VideoCodecBase *base, struct VCSession *session, struct VCSessionParams *params,
                           const char *backend_name, const struct vc_chain_wish *wish, LONG *err)
{
	const struct VCCodecInfo *row = NULL;
	vc_backends_load(base);
	struct vc_choice want = {
	    .codec = params->Codec,
	    .tag = params->CodecTag,
	    .kind = params->Kind,
	    .use = VCCF_Session,
	    .reads = params->Kind == VCK_Decoder ? 0u : vc_format_mask(params->InputFormat),
	    /* a decoder gets a converter behind it for a format it does not write (videocodec_chain.c) */
	    .writes = params->Kind == VCK_Decoder ? 0u : vc_format_mask(params->OutputFormat),
	};
	session->backend = vc_backend_choose(base, &want, backend_name, &row);
	*err = session->backend != NULL ? 0 : VCERR_NOBACKEND;
	if (session->backend == NULL)
		return;
	if (params->Kind == VCK_Decoder)
	{
		/*
		 * A decoder can have several rows, such as one for 8-bit and one for
		 * 10-bit pictures, each with its own output formats.  The choice above
		 * ignored the output format, so its row may lack the one asked for.
		 * If another row has it, use that row: the decoder then writes the
		 * format itself, and no converter is needed.
		 */
		const struct VCCodecInfo *own = vc_backend_row_writing(session->backend, &want, vc_format_mask(params->OutputFormat));
		if (own != NULL)
			row = own;
	}
	/* a converter behind the decoder when the row lacks the format asked */
	session->chain = chain_open(base, params, session->backend, row, wish, err);
}

/**
 * session_open() - Open a session on the backend that should serve it.
 * @base:         the library base
 * @params:       the parsed parameters; a SigMask without a SigTask gets the caller's task
 * @backend_name: the backend the program asked for (VCA_Backend), or NULL
 * @wish:         what the open's tags ask of a chain (VCA_Unconverted, VCA_UnconvertedCount)
 * @err:          where the result goes: 0 or a VCERR_*
 *
 * The backend is the one whose codec row for the codec, its FourCC and the
 * kind serves sessions, takes the pictures asked for and has the highest
 * priority (vc_backend_choose()), or the one @backend_name means.
 *
 * Return: the session, or NULL with *@err set.
 */
static struct VCSession *session_open(struct VideoCodecBase *base, struct VCSessionParams *params, const char *backend_name,
                                      const struct vc_chain_wish *wish, LONG *err)
{
	struct ExecBase *SysBase = base->SysBase;

	if (params->SigMask != 0 && params->SigTask == NULL)
		params->SigTask = FindTask(NULL);

	struct VCSession *session = AllocMem(sizeof(*session), MEMF_PUBLIC | MEMF_CLEAR);
	if (session == NULL)
	{
		*err = VCERR_NOMEM;
		return NULL;
	}
	ObtainSemaphore(&base->lock);
	session_choose(base, session, params, backend_name, wish, err);
	ReleaseSemaphore(&base->lock);
	if (*err == 0)
	{
		struct Library *VCBackendBase = session->backend->library; /* the VCB_* calls go through it */
		LONG backend_err = 0;
		session->handle = VCB_OpenSession(params, &backend_err);
		if (session->handle == NULL)
			*err = backend_err != 0 ? backend_err : VCERR_UNSUPPORTED;
	}
	if (*err != 0)
	{
		if (session->chain != NULL)
			chain_close(base, session); /* its converter not open yet: the chain freed */
		FreeMem(session, sizeof(*session));
		return NULL;
	}
	session->magic = VC_SESSION_MAGIC;
	session->kind = params->Kind;
	return session;
}

/**
 * session_close() - Close a session at its backend and free the record.
 * @base:    the library base
 * @session: an open session
 *
 * The magic is cleared first, so a stale pointer to the freed record is
 * refused by session_backend() for as long as the memory is not reused.
 */
static void session_close(struct VideoCodecBase *base, struct VCSession *session)
{
	struct ExecBase *SysBase = base->SysBase;
	struct Library *VCBackendBase = session->backend->library; /* the VCB_* calls go through it */
	session->magic = 0;
	if (session->chain != NULL)
		chain_close(base, session); /* the converter first: it holds the decoder's frames */
	VCB_CloseSession(session->handle);
	FreeMem(session, sizeof(*session));
}

/**
 * session_backend() - Check a client's session pointer and find its backend.
 * @session: the pointer the client passed
 *
 * Return: the backend's library base, or NULL for NULL or a pointer that is
 * not an open session.
 */
static struct Library *session_backend(const struct VCSession *session)
{
	return session != NULL && session->magic == VC_SESSION_MAGIC ? session->backend->library : NULL;
}

/* ---- the library's functions: libraries/videocodec.h documents what each does ------------- */

/**
 * names_tell() - Write the names of a session's backends where the open's tags ask for them.
 * @session: the session just opened, or NULL when the open failed
 * @tags:    the open's tags
 * @base:    the library base
 *
 * VCA_BackendName gets the backend serving the session, VCA_ConverterName
 * that of the converter behind a decoder (chain_converter_name()); a failed
 * open writes empty names.
 */
static void names_tell(const struct VCSession *session, struct TagItem *tags, struct VideoCodecBase *base)
{
	struct Library *UtilityBase = base->UtilityBase;
	char *backend = (char *)GetTagData(VCA_BackendName, 0, tags);
	char *converter = (char *)GetTagData(VCA_ConverterName, 0, tags);
	if (backend != NULL)
		strlcpy(backend, session != NULL ? session->backend->name : "", VC_BACKEND_NAME_SIZE);
	if (converter != NULL)
		strlcpy(converter, session != NULL ? chain_converter_name(session) : "", VC_BACKEND_NAME_SIZE);
}

/**
 * VC_OpenSessionTagList() - Open a session (LVO).
 * @tags: the session's tags
 * @base: the library base (A6)
 *
 * Return: the session, or NULL with the reason at VCA_ErrorPtr.
 */
struct VCSession *VC_OpenSessionTagList(struct TagItem *tags asm("a0"), struct VideoCodecBase *base asm("a6"))
{
	struct Library *UtilityBase = base->UtilityBase;
	struct VCSessionParams params;
	memset(&params, 0, sizeof(params));
	params.Size = sizeof(params);

	LONG err = session_parse(base, tags, &params, TRUE);
	struct vc_chain_wish wish = {
	    .unconverted = GetTagData(VCA_Unconverted, FALSE, tags) != 0,
	    .unconverted_count = GetTagData(VCA_UnconvertedCount, 0, tags),
	};
	struct VCSession *session =
	    err == 0 ? session_open(base, &params, (const char *)GetTagData(VCA_Backend, 0, tags), &wish, &err) : NULL;
	LONG *errp = (LONG *)GetTagData(VCA_ErrorPtr, 0, tags);
	if (errp != NULL)
		*errp = err;
	names_tell(session, tags, base);
	return session;
}

/**
 * VC_CloseSession() - Close a session and free all its objects (LVO).
 * @session: the session; NULL or a closed one is ignored
 * @base:    the library base (A6)
 */
VOID VC_CloseSession(struct VCSession *session asm("a0"), struct VideoCodecBase *base asm("a6"))
{
	if (session_backend(session) != NULL)
		session_close(base, session);
}

/**
 * VC_ImportPacket() - Make the caller's memory one of the session's packets (LVO).
 * @session:  the session
 * @side:     VCS_Input or VCS_Output
 * @data:     the memory
 * @capacity: its size in bytes
 * @base:     the library base (A6)
 *
 * Return: the packet object; NULL when the backend takes no imports or memory is short.
 */
struct VCPacket *VC_ImportPacket(struct VCSession *session asm("a0"), ULONG side asm("d0"), APTR data asm("a1"),
                                 ULONG capacity asm("d1"), struct VideoCodecBase *base asm("a6"))
{
	(void)base;
	struct Library *VCBackendBase = session_backend(session);
	return VCBackendBase != NULL ? VCB_ImportPacket(session->handle, side, data, capacity) : NULL;
}

/**
 * VC_ImportFrame() - Make the caller's memory one of the session's frames (LVO).
 * @session: the session
 * @side:    VCS_Input or VCS_Output
 * @data:    the memory, of the session's picture geometry for that side
 * @base:    the library base (A6)
 *
 * Return: the frame object; NULL when the backend (for output frames behind a
 * converter, the converter) takes no imports, or memory is short.
 */
struct VCFrame *VC_ImportFrame(struct VCSession *session asm("a0"), ULONG side asm("d0"), APTR data asm("a1"),
                               struct VideoCodecBase *base asm("a6"))
{
	(void)base;
	struct Library *VCBackendBase = session_backend(session);
	if (VCBackendBase == NULL)
		return NULL;
	if (session->chain != NULL && side == VCS_Output)
		return chain_import_frame(session, data); /* the converter's; input frames would be the decoder's, which takes packets */
	return VCB_ImportFrame(session->handle, side, data);
}

/**
 * VC_SendPacket() - Hand a filled input packet to the session (LVO).
 * @session: the session
 * @packet:  the packet, Length, Pts and Flags set
 * @base:    the library base (A6)
 *
 * Return: 0, or a VCERR_*.
 */
LONG VC_SendPacket(struct VCSession *session asm("a0"), struct VCPacket *packet asm("a1"), struct VideoCodecBase *base asm("a6"))
{
	(void)base;
	struct Library *VCBackendBase = session_backend(session);
	return VCBackendBase != NULL ? VCB_SendPacket(session->handle, packet) : VCERR_BADPARAM;
}

/**
 * VC_SendFrame() - Hand a filled input frame to the session (LVO).
 * @session: the session
 * @frame:   the frame, Pts and Flags set
 * @base:    the library base (A6)
 *
 * Return: 0, or a VCERR_*.
 */
LONG VC_SendFrame(struct VCSession *session asm("a0"), struct VCFrame *frame asm("a1"), struct VideoCodecBase *base asm("a6"))
{
	(void)base;
	struct Library *VCBackendBase = session_backend(session);
	return VCBackendBase != NULL ? VCB_SendFrame(session->handle, frame) : VCERR_BADPARAM;
}

/**
 * VC_Poll() - Take the next item the session has for the client (LVO).
 * @session: the session
 * @item:    filled with the item
 * @base:    the library base (A6)
 *
 * Return: 1 when @item was filled, 0 when nothing is left (or for a bad
 * session or @item).
 */
LONG VC_Poll(struct VCSession *session asm("a0"), struct VCItem *item asm("a1"), struct VideoCodecBase *base asm("a6"))
{
	(void)base;
	struct Library *VCBackendBase = session_backend(session);
	if (VCBackendBase == NULL || item == NULL)
		return 0;
	if (session->chain != NULL)
		return chain_poll(session, item);
	return VCB_Poll(session->handle, item);
}

/**
 * VC_ReleaseFrame() - Give an output frame back to be filled again (LVO).
 * @session: the session
 * @frame:   the frame
 * @base:    the library base (A6)
 */
VOID VC_ReleaseFrame(struct VCSession *session asm("a0"), struct VCFrame *frame asm("a1"), struct VideoCodecBase *base asm("a6"))
{
	(void)base;
	struct Library *VCBackendBase = session_backend(session);
	if (VCBackendBase == NULL)
		return;
	if (session->chain != NULL)
		chain_release_frame(session, frame);
	else
		VCB_ReleaseFrame(session->handle, frame);
}

/**
 * VC_ReleasePacket() - Give an output packet back to be filled again (LVO).
 * @session: the session
 * @packet:  the packet
 * @base:    the library base (A6)
 */
VOID VC_ReleasePacket(struct VCSession *session asm("a0"), struct VCPacket *packet asm("a1"), struct VideoCodecBase *base asm("a6"))
{
	(void)base;
	struct Library *VCBackendBase = session_backend(session);
	if (VCBackendBase != NULL)
		VCB_ReleasePacket(session->handle, packet);
}

/**
 * VC_Flush() - Drop everything queued in the session, for a seek (LVO).
 * @session: the session
 * @base:    the library base (A6)
 *
 * Return: 0, or a VCERR_*.
 */
LONG VC_Flush(struct VCSession *session asm("a0"), struct VideoCodecBase *base asm("a6"))
{
	(void)base;
	struct Library *VCBackendBase = session_backend(session);
	if (VCBackendBase == NULL)
		return VCERR_BADPARAM;
	return session->chain != NULL ? chain_flush(session) : VCB_Flush(session->handle);
}

/**
 * nothing_to_change() - Whether a parsed VC_SetAttrsTagList() asks a backend for nothing.
 * @params: the parsed change
 *
 * Return: TRUE with no change marked and no new signal.
 */
static BOOL nothing_to_change(const struct VCSessionParams *params)
{
	return params->Changed == 0 && params->SigMask == 0 && params->SigTask == NULL;
}

/**
 * skip_set() - Pass what the decoder may leave out (VCA_Skip) to the decoder's backend alone.
 * @session: the session
 * @skip:    VCSK_*
 *
 * A hint: a backend that cannot skip answers VCERR_UNSUPPORTED (or knows no
 * Skip, an ABI 1.1 one), and the change counts as made.  A chain's
 * converter has nothing to skip.  A call of its own, because a backend
 * answers one error for the whole change: mixed with other changes, an
 * UNSUPPORTED could not be told apart from a real refusal.
 *
 * Return: 0, or the backend's other error.
 */
static LONG skip_set(struct VCSession *session, ULONG skip)
{
	struct Library *VCBackendBase = session->backend->library;
	struct VCSessionParams change;
	memset(&change, 0, sizeof(change));
	change.Size = sizeof(change);
	change.Changed = VCSPF_Skip;
	change.Skip = skip;
	LONG err = VCB_SetAttrs(session->handle, &change);
	return err == VCERR_UNSUPPORTED ? 0 : err;
}

/**
 * attrs_pass() - Pass a parsed change on to a session's backend: in a chain to the converter.
 * @session: the session
 * @params:  the change
 *
 * Return: 0 for a change that asks a backend for nothing, else its answer.
 */
static LONG attrs_pass(struct VCSession *session, struct VCSessionParams *params)
{
	struct Library *VCBackendBase = session->backend->library;
	if (nothing_to_change(params))
		return 0;
	return session->chain != NULL ? chain_set_attrs(session, params) : VCB_SetAttrs(session->handle, params);
}

/**
 * attrs_apply() - Apply a parsed change to a session, and a VCA_Unconverted tag with it, in the order that opens a
 * chain's converter once.
 * @session:     the session
 * @params:      the change for the backend: in a chain, for the converter
 * @unconverted: the VCA_Unconverted tag of a session with a chain, NULL for none
 *
 * Return: 0, or the first error.
 */
static LONG attrs_apply(struct VCSession *session, struct VCSessionParams *params, const struct TagItem *unconverted)
{
	LONG err;
	if (unconverted == NULL)
		return attrs_pass(session, params);
	if (unconverted->ti_Data != 0)
	{
		/* the decoder's own pictures: the converter goes first, so the change is only kept for its next open */
		err = chain_set_unconverted(session, TRUE);
		return err != 0 ? err : attrs_pass(session, params);
	}
	/* the converter's pictures again: the change first, so the converter opens with it */
	err = attrs_pass(session, params);
	return err != 0 ? err : chain_set_unconverted(session, FALSE);
}

/**
 * VC_SetAttrsTagList() - Change a running session (LVO).
 * @session: the session
 * @tags:    the output geometry, a presenter's VCA_SourceRect, VCA_Bitrate, VCA_RequestKeyFrame, VCA_Skip or VCA_Unconverted;
 *           others are ignored
 * @base:    the library base (A6)
 *
 * Only tags marked in Changed reach the backend; a list with none is a no-op.
 * VCA_Skip goes to the decoder by itself (skip_set()), the rest after it:
 * in a chain to the converter, the decoder getting only the signal.
 *
 * VCA_Unconverted is the chain's own (chain_set_unconverted()); a session
 * without one hands out what its decoder writes anyway.  It is applied
 * together with the rest of the list (attrs_apply()).
 *
 * Return: 0, or a VCERR_*.
 */
LONG VC_SetAttrsTagList(struct VCSession *session asm("a0"), struct TagItem *tags asm("a1"), struct VideoCodecBase *base asm("a6"))
{
	struct Library *UtilityBase = base->UtilityBase;
	if (session_backend(session) == NULL)
		return VCERR_BADPARAM;

	struct VCSessionParams params;
	memset(&params, 0, sizeof(params));
	params.Size = sizeof(params);

	LONG err = session_parse(base, tags, &params, FALSE);
	if (session->kind != VCK_Presenter)
		params.Changed &= ~VCSPF_SourceRect; /* only a presenter shows another part while it runs: the others read it at the open */
	/* Skip is the decoder's: a chain would send it to the converter, and its UNSUPPORTED is dropped */
	if (err == 0 && (params.Changed & VCSPF_Skip) != 0)
	{
		err = skip_set(session, params.Skip);
		params.Changed &= ~VCSPF_Skip; /* done; the rest go to the backend below */
	}
	const struct TagItem *unconverted = session->chain != NULL ? FindTagItem(VCA_Unconverted, tags) : NULL;
	return err != 0 ? err : attrs_apply(session, &params, unconverted);
}
