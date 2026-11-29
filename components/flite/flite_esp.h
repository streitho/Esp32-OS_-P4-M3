#pragma once

#include "flite.h"

#ifdef __cplusplus
extern "C" {
#endif

void usenglish_init(cst_voice *v);
cst_lexicon *cmulex_init(void);

void cmu_grapheme_lang_init(cst_voice *v);
cst_lexicon *cmu_grapheme_lex_init(void);

cst_voice *register_cmu_us_kal(const char *voxdir);
void unregister_cmu_us_kal(cst_voice *vox);

/* Initializes Flite and registers supported languages for dynamic .flitevox loading */
void flite_esp_init(void);

#ifdef __cplusplus
}
#endif
