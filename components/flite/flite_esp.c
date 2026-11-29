#include "flite_esp.h"

static int s_flite_inited = 0;

void flite_esp_init(void)
{
    if (s_flite_inited) {
        return;
    }
    s_flite_inited = 1;
    flite_init();
    flite_add_lang("eng", usenglish_init, cmulex_init);
    flite_add_lang("usenglish", usenglish_init, cmulex_init);
    flite_add_lang("cmu_grapheme_lang", cmu_grapheme_lang_init, cmu_grapheme_lex_init);
}
