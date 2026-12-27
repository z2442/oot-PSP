#ifndef OOT_VITA_RENDER_QUEUE_H
#define OOT_VITA_RENDER_QUEUE_H

#include <stddef.h>

typedef void (*OotVitaRenderFn)(void* data);

void OotVitaRender_Init(void);
void OotVitaRender_Shutdown(void);
void OotVitaRender_Run(void* commands);

/* Called by the display-list interpreter. Fill the reserved bytes before
 * issuing another operation. NULL means use Call for a synchronous transfer. */
void* OotVitaRender_Reserve(OotVitaRenderFn fn, size_t bytes);
/* Only the last unpublished reservation can grow. Its address stays valid
 * until the next Reserve or Call. */
void* OotVitaRender_Last(OotVitaRenderFn fn);
int OotVitaRender_GrowLast(size_t bytes);
void OotVitaRender_Call(OotVitaRenderFn fn, void* data);

#endif
