#include "oot_psp_frame_interpolation.h"

#if defined(TARGET_PC) || defined(TARGET_PSP)
#include "oot_texture_animation.h"
#endif

#include <stdint.h>
#include <string.h>

#define MATRIX_CAPACITY 2048
#define HASH_SIZE 1024
#define NO_INDEX (-1)
/* A Media Engine frame renders sample N against N-1 while the game records
 * N+1, so that build keeps a third history (oot_psp_me_render.h). */
#if defined(OOT_PSP_ME_RENDER) && OOT_PSP_ME_RENDER
#define HISTORY_COUNT 3
#else
#define HISTORY_COUNT 2
#endif

typedef struct MatrixRecord {
    const void* address;
    const void* identity;
    const void* site;
    float value[4][4];
    int addressNext;
    int groupNext;
    int previous;
} MatrixRecord;

typedef struct MatrixGroup {
    const void* identity;
    const void* site;
    int head;
    int tail;
    int count;
    int next;
} MatrixGroup;

#if defined(TARGET_PC) || defined(TARGET_PSP)
#define SCROLL_CAPACITY 512
#define COLOR_CAPACITY 512
#define ALPHA_CAPACITY 8
typedef struct {
    const void* owner;
    unsigned slot;
    uint32_t opcode, rgba;
    int next;
} ColorSample;

typedef struct {
    const void* owner;
    Vtx* vertices;
    unsigned count;
    uint8_t alpha[64];
} AlphaSample;


typedef struct {
    const void* owner;
    uint32_t w0, w1;
    unsigned period;
    int next;
    int previous;
} ScrollSample;

typedef struct {
    uint8_t* dst;
    const uint8_t* mask;
    const uint8_t* flame;
    int scroll;
} TitleFire;
#ifdef TARGET_PSP
/* Renderer-owned values keep the ME from writing the actor's live arrays. */
static uint8_t sRenderAlpha[ALPHA_CAPACITY][64];
#endif
#endif

typedef struct FrameHistory {
#if defined(TARGET_PC) || defined(TARGET_PSP)
    /* Each queued frame owns its destinations until its final replay. */
    Gfx* scrollCommands[SCROLL_CAPACITY];
    Gfx* colorCommands[COLOR_CAPACITY];
    TitleFire fire[9];
    int fireCount;
    int effectsCompatible;
    int firstPass;
    ScrollSample scrolls[SCROLL_CAPACITY];
    int scrollCount;
    int scrollHeads[HASH_SIZE];
    ColorSample colors[COLOR_CAPACITY];
    int colorHeads[HASH_SIZE];
    int colorCount;
    AlphaSample alphas[ALPHA_CAPACITY];
    int alphaCount;
#endif
    MatrixRecord matrices[MATRIX_CAPACITY];
    MatrixGroup groups[MATRIX_CAPACITY];
    int addresses[HASH_SIZE];
    int buckets[HASH_SIZE];
    int count;
    int groupCount;
    int valid;
    const void* state;
    int scene;
    int room;
    int camera;
} FrameHistory;

static FrameHistory sHistory[HISTORY_COUNT];
static unsigned int sCurrent;
static unsigned int sPrevious = 1;
/* The sample pair the renderer resolves against, bound per graphics task. */
static unsigned int sRenderCurrent;
static unsigned int sRenderPrevious = 1;
static int sRenderValid;
static int sRecording;
static int sWorldScope;
static const void* sIdentity;
static float sFraction = 1.0f;

static unsigned int Hash(const void* a, const void* b) {
    uintptr_t bits = ((uintptr_t)a >> 4) ^ ((uintptr_t)b >> 2);
    return (unsigned int)(bits ^ (bits >> 10)) & (HASH_SIZE - 1);
}

static const void* MatrixAddress(const void* address) {
#if defined(TARGET_PSP)
    return (const void*)((uintptr_t)address & ~(uintptr_t)0x40000000U);
#else
    return address;
#endif
}

void OotPspFrameInterpolation_Reset(void) {
    unsigned int i;

    for (i = 0; i < HISTORY_COUNT; i++) {
        sHistory[i].valid = 0;
    }
#if defined(TARGET_PC) || defined(TARGET_PSP)
    sHistory[sCurrent].fireCount = 0;
#endif
    sRenderValid = 0;
    sRecording = sWorldScope = 0;
    sIdentity = NULL;
    sFraction = 1.0f;
}

void OotPspFrameInterpolation_Begin(const void* state, int scene, int room, int camera, int enabled) {
    FrameHistory* current;

    sPrevious = sCurrent;
    sCurrent = (sCurrent + 1) % HISTORY_COUNT;
    current = &sHistory[sCurrent];
    current->count = current->groupCount = current->valid = 0;
#if defined(TARGET_PC) || defined(TARGET_PSP)
    current->scrollCount = current->colorCount = current->alphaCount = 0;
    memset(current->colorHeads, 0xff, sizeof(current->colorHeads));
    memset(current->scrollHeads, 0xff, sizeof(current->scrollHeads));
    current->fireCount = current->effectsCompatible = 0;
    current->firstPass = 1;
#endif
    current->state = state;
    current->scene = scene;
    current->room = room;
    current->camera = camera;
    memset(current->addresses, 0xff, sizeof(current->addresses));
    memset(current->buckets, 0xff, sizeof(current->buckets));
    sRecording = enabled;
    sWorldScope = 0;
    sIdentity = state;
}

void OotPspFrameInterpolation_SetContext(int scene, int room, int camera) {
    sHistory[sCurrent].scene = scene;
    sHistory[sCurrent].room = room;
    sHistory[sCurrent].camera = camera;
}

int OotPspFrameInterpolation_HasSample(void) {
    return sHistory[sCurrent].valid;
}

void OotPspFrameInterpolation_SetWorldScope(int enabled) {
    sWorldScope = enabled;
    sIdentity = sHistory[sCurrent].state;
}

void OotPspFrameInterpolation_SetIdentity(const void* identity) {
    sIdentity = identity != NULL ? identity : sHistory[sCurrent].state;
}

void OotPspFrameInterpolation_ForgetIdentity(const void* identity) {
    unsigned int pool;
    int i;

    /* An actor allocation can be reused for a different actor in the same tick. */
    for (pool = 0; pool < HISTORY_COUNT; pool++) {
#if defined(TARGET_PC) || defined(TARGET_PSP)
        for (i = 0; i < sHistory[pool].colorCount; i++) {
            if (sHistory[pool].colors[i].owner == identity) {
                sHistory[pool].colors[i].owner = NULL;
            }
        }
        for (i = 0; i < sHistory[pool].alphaCount; i++) {
            if (sHistory[pool].alphas[i].owner == identity) {
                sHistory[pool].alphas[i].owner = NULL;
            }
        }
        for (i = 0; i < sHistory[pool].scrollCount; i++) {
            if (sHistory[pool].scrolls[i].owner == identity) {
                sHistory[pool].scrolls[i].owner = NULL;
            }
        }
#endif
        for (i = 0; i < sHistory[pool].count; i++) {
            if (sHistory[pool].matrices[i].identity == identity) {
                sHistory[pool].matrices[i].identity = NULL;
                sHistory[pool].matrices[i].previous = NO_INDEX;
            }
        }
        for (i = 0; i < sHistory[pool].groupCount; i++) {
            if (sHistory[pool].groups[i].identity == identity) {
                sHistory[pool].groups[i].identity = NULL;
            }
        }
    }
}

static int FindMatrix(const FrameHistory* history, const void* address) {
    int index;
    for (index = history->addresses[Hash(address, NULL)]; index != NO_INDEX;
         index = history->matrices[index].addressNext) {
        if (history->matrices[index].address == address) {
            return index;
        }
    }
    return NO_INDEX;
}

void OotPspFrameInterpolation_Record(const void* address, const float value[4][4], const void* site) {
    FrameHistory* current = &sHistory[sCurrent];
    MatrixRecord* record;
    unsigned int bucket;
    int index;

    if (!sRecording || !sWorldScope || address == NULL) {
        return;
    }
    address = MatrixAddress(address);
    index = FindMatrix(current, address);
    if (index == NO_INDEX) {
        if (current->count == MATRIX_CAPACITY) {
            /* Overflow invalidates the whole sample, including its history. */
            sRecording = 0;
            return;
        }
        bucket = Hash(address, NULL);
        index = current->count++;
        current->matrices[index].addressNext = current->addresses[bucket];
        current->addresses[bucket] = index;
    }
    record = &current->matrices[index];
    record->address = address;
    record->identity = sIdentity;
    record->site = site;
    record->groupNext = record->previous = NO_INDEX;
    memcpy(record->value, value, sizeof(record->value));
}

/* A distinct site keeps the string separate from other player attachments
 * even when the number of matrices emitted by the player changes. */
static char sWeaponStringSite;

void OotPspFrameInterpolation_MarkWeaponString(const void* address) {
    FrameHistory* current = &sHistory[sCurrent];
    if (sRecording && sWorldScope) {
        int index = FindMatrix(current, MatrixAddress(address));
        if (index != NO_INDEX) {
            current->matrices[index].site = &sWeaponStringSite;
        }
    }
}

static int FindGroup(FrameHistory* history, const void* identity, const void* site) {
    int group;
    for (group = history->buckets[Hash(identity, site)]; group != NO_INDEX; group = history->groups[group].next) {
        if (history->groups[group].identity == identity && history->groups[group].site == site) {
            return group;
        }
    }
    return NO_INDEX;
}

void OotPspFrameInterpolation_End(void) {
    FrameHistory* current = &sHistory[sCurrent];
    FrameHistory* previous = &sHistory[sPrevious];
    int i;
    int compatible = previous->valid && current->state == previous->state && current->scene == previous->scene &&
                     current->room == previous->room && current->camera == previous->camera;

    current->valid = sRecording && current->count != 0;
#if defined(TARGET_PC) || defined(TARGET_PSP)
    current->valid |= sRecording &&
                      (current->fireCount || current->scrollCount || current->alphaCount || current->colorCount);
    current->effectsCompatible = compatible && current->valid;
#endif
    sRecording = sWorldScope = 0;
    if (!current->valid) {
        return;
    }
    for (i = 0; i < current->count; i++) {
        MatrixRecord* matrix = &current->matrices[i];
        int index = FindGroup(current, matrix->identity, matrix->site);
        MatrixGroup* group;
        if (index == NO_INDEX) {
            unsigned int bucket = Hash(matrix->identity, matrix->site);
            index = current->groupCount++;
            group = &current->groups[index];
            group->identity = matrix->identity;
            group->site = matrix->site;
            group->head = group->tail = NO_INDEX;
            group->count = 0;
            group->next = current->buckets[bucket];
            current->buckets[bucket] = index;
        }
        group = &current->groups[index];
        if (group->tail != NO_INDEX) {
            current->matrices[group->tail].groupNext = i;
        } else {
            group->head = i;
        }
        group->tail = i;
        group->count++;
    }
    if (!compatible) {
        return;
    }
    for (i = 0; i < current->groupCount; i++) {
        MatrixGroup* group = &current->groups[i];
        int oldGroup = FindGroup(previous, group->identity, group->site);
        if (group->identity != NULL && oldGroup != NO_INDEX && group->count == previous->groups[oldGroup].count) {
            int a = group->head;
            int b = previous->groups[oldGroup].head;
            while (a != NO_INDEX) {
                current->matrices[a].previous = b;
                a = current->matrices[a].groupNext;
                b = previous->matrices[b].groupNext;
            }
        }
    }
}

void OotPspFrameInterpolation_SetFraction(float fraction) {
    sFraction = fraction >= 0.0f && fraction <= 1.0f ? fraction : 1.0f;
}

static int CanBlend(const float a[4][4], const float b[4][4], int weaponString) {
    float distance = 0.0f;
    int row, column;
    for (row = 0; row < 4; row++) {
        for (column = 0; column < 4; column++) {
            if (!__builtin_isfinite(a[row][column]) || !__builtin_isfinite(b[row][column])) {
                return 0;
            }
        }
    }
    for (column = 0; column < 3; column++) {
        float delta = a[3][column] - b[3][column];
        distance += delta * delta;
    }
    if (distance > 1000.0f * 1000.0f) {
        return 0;
    }
    /* Snap teleports, flips and abrupt scale changes instead of collapsing a
     * skeleton through a singular transform halfway through the interval. */
    for (row = 0; row < 3; row++) {
        float dot = 0.0f, aa = 0.0f, bb = 0.0f;
        /* The string spring deliberately passes through zero
         * and reverses local Y. The other axes still track the hand. */
        if (weaponString && row == 1) {
            continue;
        }
        for (column = 0; column < 3; column++) {
            dot += a[row][column] * b[row][column];
            aa += a[row][column] * a[row][column];
            bb += b[row][column] * b[row][column];
        }
        if (dot <= 0.0f || aa > bb * 16.0f || bb > aa * 16.0f) {
            return 0;
        }
    }
    return 1;
}

void OotPspFrameInterpolation_CaptureRender(unsigned int* current, unsigned int* previous, int* valid) {
    *current = sCurrent;
    *previous = sPrevious;
    *valid = sHistory[sCurrent].valid;
}

void OotPspFrameInterpolation_BindRender(unsigned int current, unsigned int previous, int valid) {
    sRenderCurrent = current < HISTORY_COUNT ? current : 0;
    sRenderPrevious = previous < HISTORY_COUNT ? previous : 0;
    sRenderValid = valid && sRenderCurrent != sRenderPrevious;
}

void OotPspFrameInterpolation_Resolve(const void* address, float value[4][4]) {
    FrameHistory* current = &sHistory[sRenderCurrent];
    int index;
    int row, column;
    const float (*previous)[4];

    if (sFraction >= 1.0f || !sRenderValid || !current->valid) {
        return;
    }
    address = MatrixAddress(address);
    index = FindMatrix(current, address);
    if (index == NO_INDEX || current->matrices[index].previous == NO_INDEX) {
        return;
    }
    previous = sHistory[sRenderPrevious].matrices[current->matrices[index].previous].value;
    if (!CanBlend(previous, value, current->matrices[index].site == &sWeaponStringSite)) {
        return;
    }
    for (row = 0; row < 4; row++) {
        for (column = 0; column < 4; column++) {
            value[row][column] = previous[row][column] + (value[row][column] - previous[row][column]) * sFraction;
        }
    }
}

#if defined(TARGET_PC) || defined(TARGET_PSP)
/* Match translucent draw colors by actor and command offset. Ignore
 * embedded data following a branch and never edit a static display list. */
void OotTexture_RecordEffectColors(Gfx* first, Gfx* end) {
    FrameHistory* h = &sHistory[sCurrent];
    if (!sRecording || !sIdentity || !sWorldScope) {
        return;
    }
    for (Gfx* cmd = first; cmd < end && h->colorCount < COLOR_CAPACITY; cmd++) {
        uint32_t op = cmd->words.w0;
        if ((op >> 16) == ((G_DL << 8) | G_DL_NOPUSH)) {
            break;
        }
        if ((op >> 16) != (G_SETPRIMCOLOR << 8) && op != ((uint32_t)G_SETENVCOLOR << 24)) {
            continue;
        }
        unsigned slot = cmd - first;
        unsigned bucket = Hash(sIdentity, NULL) ^ (slot & (HASH_SIZE - 1));
        int index = h->colorCount++;
        h->colors[index] = (ColorSample){ sIdentity, slot, op, cmd->words.w1, h->colorHeads[bucket] };
        h->colorHeads[bucket] = index;
        h->colorCommands[index] = cmd;
    }
}

void OotTexture_RecordVertexAlpha(Vtx* vertices, unsigned count) {
    FrameHistory* h = &sHistory[sCurrent];
    if (!sRecording || h->alphaCount == ALPHA_CAPACITY || count > sizeof(h->alphas[0].alpha)) {
        return;
    }
    AlphaSample* sample = &h->alphas[h->alphaCount++];
    sample->owner = sIdentity;
    sample->vertices = vertices;
    sample->count = count;
    for (unsigned i = 0; i < count; i++) {
        sample->alpha[i] = vertices[i].v.cn[3];
    }
}

static unsigned BlendByte(uint8_t old, uint8_t now, unsigned pass, unsigned passes) {
    return (old * (passes - pass) + now * pass + passes / 2) / passes;
}

static void AnimateFades(FrameHistory* h, FrameHistory* old, unsigned pass, unsigned passes) {
    for (int i = 0; i < h->colorCount; i++) {
        ColorSample* b = &h->colors[i];
        Gfx* cmd = h->colorCommands[i];
        if (!b->owner || !cmd) {
            continue;
        }
        if (h->firstPass && (cmd->words.w0 != b->opcode || cmd->words.w1 != b->rgba)) {
            h->colorCommands[i] = NULL;
            continue;
        }
        if (pass == passes) {
            cmd->words.w1 = b->rgba;
            continue;
        }
        unsigned bucket = Hash(b->owner, NULL) ^ (b->slot & (HASH_SIZE - 1));
        for (int j = old->colorHeads[bucket]; j != NO_INDEX; j = old->colors[j].next) {
            ColorSample* a = &old->colors[j];
            if (a->owner == b->owner && a->slot == b->slot && a->opcode == b->opcode) {
                if (a->rgba != b->rgba) {
                    uint32_t rgba = 0;
                    for (unsigned shift = 0; shift < 32; shift += 8) {
                        rgba |= BlendByte(a->rgba >> shift, b->rgba >> shift, pass, passes) << shift;
                    }
                    cmd->words.w1 = rgba;
                }
                break;
            }
        }
    }
    for (int i = 0; i < h->alphaCount; i++) {
        AlphaSample* b = &h->alphas[i];
        for (int j = 0; j < old->alphaCount; j++) {
            AlphaSample* a = &old->alphas[j];
            if (b->owner && a->owner == b->owner && a->vertices == b->vertices && a->count == b->count) {
                for (unsigned k = 0; k < b->count; k++) {
                    uint8_t alpha = BlendByte(a->alpha[k], b->alpha[k], pass, passes);
#ifdef TARGET_PSP
                    sRenderAlpha[i][k] = alpha;
#else
                    b->vertices[k].v.cn[3] = alpha;
#endif
                }
                break;
            }
        }
    }
}

#ifdef TARGET_PSP
const uint8_t* OotTexture_GetVertexAlpha(const Vtx* vertices, unsigned count) {
    const FrameHistory* h = &sHistory[sRenderCurrent];
    if (!sRenderValid) {
        return NULL;
    }
    for (int i = 0; i < h->alphaCount; i++) {
        const AlphaSample* sample = &h->alphas[i];
        uintptr_t offset = (uintptr_t)MatrixAddress(vertices) - (uintptr_t)MatrixAddress(sample->vertices);
        if (count <= sample->count && offset <= (sample->count - count) * sizeof(Vtx)) {
            return sRenderAlpha[i] + offset / sizeof(Vtx);
        }
    }
    return NULL;
}
#endif

void OotTexture_RecordScroll(Gfx* command, unsigned period) {
    FrameHistory* history = &sHistory[sCurrent];
    if (!sRecording || history->scrollCount == SCROLL_CAPACITY) {
        return;
    }
    int index = history->scrollCount++;
    unsigned bucket = Hash(sIdentity, NULL);
    history->scrolls[index] = (ScrollSample){ sIdentity, command->words.w0, command->words.w1, period,
                                              history->scrollHeads[bucket], NO_INDEX };
    history->scrollHeads[bucket] = index;
    history->scrollCommands[index] = command;
}

int OotTexture_RecordTitleFire(uint8_t* dst, const uint8_t* mask, const uint8_t* flame, int scroll) {
    FrameHistory* current = &sHistory[sCurrent];
    if (!sRecording || current->fireCount == 9) {
        return 0;
    }
    current->fire[current->fireCount].dst = dst;
    current->fire[current->fireCount].mask = mask;
    current->fire[current->fireCount].flame = flame;
    current->fire[current->fireCount].scroll = scroll & 127;
    current->fireCount++;
    return 1;
}

/* The title advances by two quarter-texels per simulation tick. Keep
 * sub-texel precision until sampling, including across the 32-row wrap. */
static void AnimateTitleFire(FrameHistory* current, unsigned pass, unsigned passes) {
    const unsigned scale = 4 * passes;
    uint8_t samples[64 * 32];
    for (int i = 0; i < current->fireCount; i++) {
        const uint8_t* flame = current->fire[i].flame;
        const uint8_t* mask = current->fire[i].mask;
        uint8_t* dst = current->fire[i].dst;
        /* All nine masks normally share one scroll phase and noise map. */
        if (i == 0 || flame != current->fire[i - 1].flame || current->fire[i].scroll != current->fire[i - 1].scroll) {
            unsigned phase = current->fire[i].scroll * passes + 2 * (passes - pass);
            for (unsigned y = 0; y < 64; y++) {
                unsigned pos = phase + 2 * y * passes;
                unsigned row = pos / scale;
                unsigned frac = pos % scale;
                const uint8_t* a = flame + (row & 31) * 32;
                const uint8_t* b = flame + ((row + 1) & 31) * 32;
                for (unsigned x = 0; x < 32; x++) {
                    samples[y * 32 + x] = (a[x] * (scale - frac) + b[x] * frac + scale / 2) / scale;
                }
            }
        }
        for (unsigned j = 0; j < sizeof(samples); j++) {
            unsigned intensity = samples[j];
            unsigned pair = mask[j];
            dst[2 * j] = (intensity * (pair >> 4) + 7) / 15;
            dst[2 * j + 1] = (intensity * (pair & 15) + 7) / 15;
        }
    }
}

static int ScrollOffset(unsigned old, unsigned now, unsigned period, unsigned pass, unsigned passes) {
    int delta = (int)((now - old + period / 2) % period) - (int)(period / 2);
    /* Snap discontinuities rather than sweeping over an unrelated tile. */
    if (delta < -64 || delta > 64) {
        return 0;
    }
    int distance = (delta < 0 ? -delta : delta) * (passes - pass);
    int offset = (distance + passes / 2) / passes;
    return delta < 0 ? offset : -offset;
}

void OotTexture_AnimateTextures(unsigned pass, unsigned passes) {
    FrameHistory* current = &sHistory[sRenderCurrent];
    FrameHistory* previous = &sHistory[sRenderPrevious];
    AnimateTitleFire(current, pass, passes);
#ifdef TARGET_PSP
    for (int i = 0; i < current->alphaCount; i++) {
        memcpy(sRenderAlpha[i], current->alphas[i].alpha, current->alphas[i].count);
    }
#endif
    if (pass == passes) {
        current->fireCount = 0;
    }
    if (!current->effectsCompatible || !sRenderValid || passes == 1) {
        return;
    }
    AnimateFades(current, previous, pass, passes);
    /* Both chains run newest to oldest. Match by owner so another actor
     * appearing earlier in the display list cannot stall this animation. */
    for (int i = current->scrollCount - 1; i >= 0; i--) {
        ScrollSample* b = &current->scrolls[i];
        Gfx* cmd = current->scrollCommands[i];
        if (!b->owner) {
            continue;
        }
        if (current->firstPass) {
            int* link = &previous->scrollHeads[Hash(b->owner, NULL)];
            while (*link != NO_INDEX) {
                ScrollSample* candidate = &previous->scrolls[*link];
                if (candidate->owner == b->owner) {
                    b->previous = *link;
                    *link = candidate->next;
                    break;
                }
                link = &candidate->next;
            }
            /* A caller can replace commands after building a scroll list. */
            if (cmd->words.w0 != b->w0 || cmd->words.w1 != b->w1) {
                b->previous = NO_INDEX;
            }
        }
        if (b->previous == NO_INDEX) {
            continue;
        }
        const ScrollSample* a = &previous->scrolls[b->previous];
        if (a->period != b->period || (a->w1 >> 24) != (b->w1 >> 24) ||
            a->w1 - a->w0 != b->w1 - b->w0 || a->w0 == b->w0) {
            continue;
        }
        if (pass == passes) {
            cmd->words.w0 = b->w0;
            cmd->words.w1 = b->w1;
            continue;
        }
        unsigned x = (b->w0 >> 12) & 4095;
        unsigned y = b->w0 & 4095;
        int dx = ScrollOffset((a->w0 >> 12) & 4095, x, b->period, pass, passes);
        int dy = ScrollOffset(a->w0 & 4095, y, b->period, pass, passes);
        unsigned u = (x + dx) % b->period;
        unsigned v = (y + dy) % b->period;
        unsigned right = ((b->w1 >> 12) + u - x) & 4095;
        unsigned bottom = (b->w1 + v - y) & 4095;
        cmd->words.w0 = (b->w0 & 0xff000000U) | (u << 12) | v;
        cmd->words.w1 = (b->w1 & 0xff000000U) | (right << 12) | bottom;
    }
    current->firstPass = 0;
    if (pass == passes) {
        current->effectsCompatible = 0;
    }
}
#endif
