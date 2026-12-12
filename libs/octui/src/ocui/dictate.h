/*
 * OpenChime TUI — voice input in the composer (VOICE-INPUT.md), as the
 * graphical client has it (libs/ocgui/src/ocg/composer.dictate.c): push to
 * talk, whose words come back for the composer, and free talk, which the daemon
 * posts as they are said. The voice library finds where an utterance ends and
 * cancels this client's own sound; the core sends it; this holds the session,
 * ends it when the conversation on screen is another, and keeps a status line
 * that says where it stands.
 *
 * A terminal says when a key is pressed and, while it is held, again and again,
 * but never when it is let go. So the talk key is held while its repeats come:
 * the first may take the keyboard's whole delay, the rest follow closely.
 *
 * Both what it records through and what it reads and tells are tables, so a test
 * drives it with no microphone and no connection.
 */

#ifndef OCUI_DICTATE_H
#define OCUI_DICTATE_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

/* Sends one utterance, on the capture thread (ocvo_dictate_send). */
typedef void (*ocui_dictate_out)(void *ctx, uint8_t mode, uint64_t channel_id, uint64_t thread_root,
                                 const int16_t *pcm, size_t samples);

/* A microphone open for one conversation, in one mode. */
typedef struct {
    void *(*start)(ocui_dictate_out out, void *ctx, uint8_t mode, uint64_t channel_id, uint64_t thread_root,
                   uint32_t max_ms, int *err);     /* NULL with *err an OCVO_DICTATE_* */
    void  (*stop)(void *s, int send_rest);
    int   (*speaking)(void *s);
} ocui_mic_ops;

/* ocvo_dictate, over the platform's default microphone. */
extern const ocui_mic_ops ocui_mic_ocvo;

/* The core: the client's command and the model's answers (client.h, model.h). */
typedef struct {
    void     *ctx;
    int      (*available)(void *ctx);                          /* oca_model_stt_available */
    int      (*may_free)(void *ctx, uint64_t channel_id);      /* its words may be posted here */
    uint32_t (*max_ms)(void *ctx);
    void     (*send)(void *ctx, uint8_t mode, uint64_t channel_id, uint64_t thread_root,
                     const int16_t *pcm, size_t samples);      /* from any thread */
    int      (*take)(void *ctx, uint64_t channel_id, uint64_t thread_root, char **words);
    uint32_t (*answered)(void *ctx);                           /* how many utterances came back, ever */
    uint32_t (*refused)(void *ctx, uint16_t *code);            /* how many were refused, and the last one's why */
} ocui_dictate_src;

#define OCUI_TALK_FIRST_MS  1100   /* the longest a keyboard waits before it repeats a held key */
#define OCUI_TALK_REPEAT_MS 350    /* and, once it does, the longest gap that is still holding it */

typedef struct {
    const ocui_mic_ops *mic;
    ocui_dictate_src    src;
    void               *session;          /* the microphone, open; NULL when not listening */
    uint8_t             mode;              /* OCW_STT_MODE_PTT or _FREE, while open */
    uint64_t            channel, root;
    uint64_t            key_ms;            /* the talk key last seen */
    int                 repeating;         /* it has repeated: held by a keyboard that does */
    atomic_uint         sent;
    uint32_t            answered_from;     /* src.answered when the first of `sent` went */
    uint32_t            refused_seen;
    char                status[120];       /* the status line; "" before it was ever used */
} ocui_dictate;

void ocui_dictate_init(ocui_dictate *d, const ocui_mic_ops *mic, const ocui_dictate_src *src);

/* The talk key seen at `now_ms`, in conversation `channel` (thread `root`, 0
 * for none): opens the microphone, or goes on holding it. */
void ocui_dictate_talk(ocui_dictate *d, uint64_t channel, uint64_t root, uint64_t now_ms);
/* Free talk on, or off. */
void ocui_dictate_free(ocui_dictate *d, uint64_t channel, uint64_t root);

/* Once a loop: the conversation on screen is `channel` and `root`. Ends push to
 * talk when the key was let go, and either when the conversation is another's;
 * gives the oldest words come back for this composer in `*words` (heap, the
 * caller's), NULL for none. 1 when the status line changed or there are words. */
int ocui_dictate_tick(ocui_dictate *d, uint64_t channel, uint64_t root, uint64_t now_ms, char **words);

/* The status line ("Voice input: listening"), or "" when there is nothing to say. */
const char *ocui_dictate_status(const ocui_dictate *d);
/* It set to `s`: why a key did nothing. */
void ocui_dictate_say(ocui_dictate *d, const char *s);

/* `words` put in at the end of `text`, where a terminal composer's cursor is,
 * with a space between them and what is there; as many whole characters as fit
 * `cap`. `*len` is the text's length. */
void ocui_dictate_put(char *text, size_t *len, size_t cap, const char *words);

/* Stop and let go of the microphone, as when the program closes or a workspace goes. */
void ocui_dictate_drop(ocui_dictate *d);

#endif /* OCUI_DICTATE_H */
