/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * present.c - DECODE's PRESENT: the decoder's own pictures shown on a plane
 * of the display, over the default public screen, by a presenter session
 * (VCK_Presenter; developer-guide.md 2.6).
 *
 * The presenter opens with the first picture, whose frame says what it has
 * to show, and scales the visible picture to the largest size of its shape
 * the screen holds, centred.  Each of the decoder's frames is imported into
 * it once.  A frame sent is the display's until the presenter returns it:
 * only then does the decoder get it back.  Nothing paces the pictures: one
 * that comes while another still waits for the vertical blank takes its
 * place, and the decoder stands when the display has all of its frames.
 */
#ifdef __INTELLISENSE__
#include <clib/exec_protos.h>
#include <clib/intuition_protos.h>
#include <clib/videocodec_protos.h>
#else
#include <proto/exec.h>
#include <proto/intuition.h>
#include <proto/videocodec.h>
#endif

#include <exec/memory.h>
#include <intuition/screens.h>

#include <emu68test/kv.h>

#include "commands.h"

#define PRESENT_IMPORTS 32u /* decoder frames the presenter knows at most: a picture buffer of 16 and the spare ones */

/* One of the decoder's frames as the presenter knows it */
struct present_import
{
	APTR data;               /* the frame's buffer: what the two have in common */
	struct VCFrame *shown;   /* the presenter's frame over it */
	struct VCFrame *decoder; /* the decoder's frame while the display has the picture, else NULL */
};

struct present
{
	struct tool *tool;
	struct Library *intuition;  /* intuition.library, for the screen */
	struct VCSession *session;  /* the presenter; opened with the first picture, NULL until then */
	struct present_import imports[PRESENT_IMPORTS];
	ULONG import_count;
	ULONG sent;                 /* pictures the presenter took */
	ULONG returned;             /* frames it gave back */
	LONG error;                 /* the first VCERR_* of the presenter, 0 for none */
};

/**
 * present_new() - PRESENT: make ready to show a decoder's pictures.
 * @t:      the tool
 * @wanted: PRESENT was given
 *
 * Return: the state for the other calls; NULL when not wanted, which makes
 * each of them do nothing, and without memory.
 */
struct present *present_new(struct tool *t, BOOL wanted)
{
	struct present *p = wanted ? AllocVec(sizeof(*p), MEMF_ANY | MEMF_CLEAR) : NULL;
	if (p != NULL)
		p->tool = t;
	return p;
}

/**
 * present_fail() - Note the presenter's first error.
 * @p:     the state
 * @error: VCERR_*
 *
 * Return: FALSE, for the caller to return.
 */
static BOOL present_fail(struct present *p, LONG error)
{
	if (p->error == 0)
		p->error = error != 0 ? error : VCERR_UNSUPPORTED;
	return FALSE;
}

/**
 * present_place() - Where on a screen a picture goes: as large as the screen holds it in its shape, centred.
 * @screen: the screen
 * @crop:   the visible picture in its frame
 *
 * Return: the rectangle, in the screen's pixels.
 */
static struct VCRect present_place(const struct Screen *screen, const struct VCRect *crop)
{
	LONG width = screen->Width, height = crop->Height * width / crop->Width;
	if (height > screen->Height)
	{
		height = screen->Height;
		width = crop->Width * height / crop->Height;
	}
	return (struct VCRect){.X = (screen->Width - width) / 2, .Y = (screen->Height - height) / 2, .Width = width, .Height = height};
}

/**
 * present_open() - Open the presenter for frames laid out as the first one is.
 * @p:           the state, no session open
 * @f:           the decoder's first frame
 * @color_space: VCCS_* of the stream
 *
 * It signals with the tool's own signal, so the decode's one wait serves
 * both sessions.
 *
 * Return: TRUE, FALSE with the error noted.
 */
static BOOL present_open(struct present *p, const struct VCFrame *f, ULONG color_space)
{
	struct Library *IntuitionBase = p->intuition = OpenLibrary((CONST_STRPTR) "intuition.library", 39);
	struct Screen *screen = IntuitionBase != NULL ? LockPubScreen(NULL) : NULL;
	if (screen == NULL || f->Crop.Width <= 0 || f->Crop.Height <= 0)
		return present_fail(p, VCERR_BADPARAM);
	struct VCRect place = present_place(screen, &f->Crop);
	LONG error = 0;
	p->session = VC_OpenSessionTags(VCA_Codec, VCC_Raw, VCA_Kind, VCK_Presenter, VCA_Screen, (ULONG)screen, VCA_InputFormat,
	                                f->Format, VCA_Width, f->Width, VCA_Height, f->Height, VCA_InputPitch, f->Pitch[0],
	                                VCA_ColorSpace, color_space, VCA_SourceRect, (ULONG)&f->Crop, VCA_DestRect, (ULONG)&place,
	                                VCA_SigTask, (ULONG)p->tool->waiter.task, VCA_SigMask, waiter_sigmask(&p->tool->waiter),
	                                BACKEND_TAG(p->tool), VCA_ErrorPtr, (ULONG)&error, TAG_DONE);
	UnlockPubScreen(NULL, screen);
	return p->session != NULL || present_fail(p, error);
}

/**
 * present_import() - The presenter's record of one of the decoder's frames, made when the frame first comes.
 * @p: the state, the session open
 * @f: the decoder's frame
 *
 * Return: the record; NULL with the error noted when the display cannot
 * read the frame's memory, or the presenter knows as many as it can.
 */
static struct present_import *present_import(struct present *p, const struct VCFrame *f)
{
	for (ULONG i = 0; i < p->import_count; i++)
		if (p->imports[i].data == f->Data)
			return &p->imports[i];
	struct VCFrame *shown = p->import_count < PRESENT_IMPORTS ? VC_ImportFrame(p->session, VCS_Input, f->Data) : NULL;
	if (shown == NULL)
	{
		present_fail(p, VCERR_DEVMEM);
		return NULL;
	}
	struct present_import *import = &p->imports[p->import_count++];
	*import = (struct present_import){.data = f->Data, .shown = shown};
	return import;
}

/**
 * present_frame() - Show one of the decoder's own pictures.
 * @p:           the state; NULL takes nothing
 * @f:           the decoder's frame
 * @color_space: VCCS_* of the stream, for the presenter's open
 *
 * Return: TRUE with the frame the display's, until present_poll() gives it
 * back to the decoder; FALSE when it was not taken, and is the caller's to
 * release.
 */
BOOL present_frame(struct present *p, struct VCFrame *f, ULONG color_space)
{
	if (p == NULL || p->error != 0 || (p->session == NULL && !present_open(p, f, color_space)))
		return FALSE;
	struct present_import *import = present_import(p, f);
	if (import == NULL || import->decoder != NULL)
		return FALSE;
	import->shown->Pts = f->Pts;
	LONG error = VC_SendFrame(p->session, import->shown);
	if (error != 0)
		return present_fail(p, error);
	import->decoder = f;
	p->sent++;
	return TRUE;
}

/**
 * present_poll() - Give the decoder back every frame the display has stopped reading.
 * @p:       the state; NULL does nothing
 * @decoder: the decoder's session
 */
void present_poll(struct present *p, struct VCSession *decoder)
{
	struct VCItem item;
	while (p != NULL && p->session != NULL && VC_Poll(p->session, &item))
	{
		if (item.Type != VCIT_FrameReturned)
			continue;
		for (ULONG i = 0; i < p->import_count; i++)
		{
			struct present_import *import = &p->imports[i];
			if (import->shown != item.u.Frame || import->decoder == NULL)
				continue;
			VC_ReleaseFrame(decoder, import->decoder);
			import->decoder = NULL;
			p->returned++;
		}
	}
}

/**
 * present_close() - Take the pictures off the display, and print what was shown.
 * @p:       the state, freed here; NULL does nothing
 * @decoder: the decoder's session, still open
 *
 * The presenter's close returns when the display reads none of the
 * decoder's frames; those it still had go back to the decoder then.
 *
 * Return: TRUE; FALSE when the presenter failed, which fails the run.
 */
BOOL present_close(struct present *p, struct VCSession *decoder)
{
	if (p == NULL)
		return TRUE;
	present_poll(p, decoder);
	if (p->session != NULL)
		VC_CloseSession(p->session);
	for (ULONG i = 0; i < p->import_count; i++)
		if (p->imports[i].decoder != NULL)
			VC_ReleaseFrame(decoder, p->imports[i].decoder);
	kv_unum("present.sent", p->sent);
	kv_unum("present.returned", p->returned);
	kv_num("present.error", p->error);
	BOOL fine = p->error == 0;
	if (!fine)
		kv_str("fail", "PRESENT: the presenter did not take the pictures");
	if (p->intuition != NULL)
		CloseLibrary(p->intuition);
	FreeVec(p);
	return fine;
}
