#ifndef CC_PROMPT_MAPPING_H
#define CC_PROMPT_MAPPING_H

typedef enum {
    CC_PROMPT_WAITING = 0,
    CC_PROMPT_COLLECT_PROMPT,
    CC_PROMPT_REJECTED,
    CC_PROMPT_UNAVAILABLE,
    CC_PROMPT_LOW_BALANCE,
    CC_PROMPT_BUSY,
    CC_PROMPT_NOT_AVAILABLE_TO_PAY,
    CC_PROMPT_MCA_SENT,
    CC_PROMPT_MCA_NOT_SENT,
    CC_PROMPT_FUNDLESS,
    CC_PROMPT_DIAL_TONE,
    CC_PROMPT_MOH,
    CC_PROMPT_B_CONNECTED,
    CC_PROMPT_INCOMPLETE_NUMBER,
    /* TalkXtra (low-balance bundle purchase) */
    CC_PROMPT_TX_MENU,
    CC_PROMPT_TX_REMINDER,
    CC_PROMPT_TX_INVALID,
    CC_PROMPT_TX_UNABLE,
    CC_PROMPT_TX_HOLD,
    CC_PROMPT_TX_NOT_CHARGED,   /* TalkXtra initiate failed */
    CC_PROMPT_TX_B_NOT_CHARGED, /* B unreachable / no answer / busy / cancel */
    CC_PROMPT_COUNT
} cc_prompt_tag_t;

int cc_prompt_mapping_load(const char *path);
const char *cc_prompt_get_path(cc_prompt_tag_t tag);
const char *cc_prompt_tag_name(cc_prompt_tag_t tag);

/* In-memory PCM for a mapped WAV (loaded once at startup). */
typedef struct cc_wav_pcm {
    const void *pcm;
    unsigned    nbytes;
    unsigned    clock_rate;
    unsigned    channel_count;
    unsigned    bits_per_sample;
    int         duration_ms;
} cc_wav_pcm_t;

const cc_wav_pcm_t *cc_prompt_cache_get(const char *path);

#endif /* CC_PROMPT_MAPPING_H */
