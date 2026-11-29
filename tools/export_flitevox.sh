#!/usr/bin/env bash
# Exports CMU Flite ClusterGen voices (cmu_us_slt.flitevox, cmu_us_rms.flitevox)
# from components/flite/flite_src into <out_dir>/models/tts/ for the ESP32-P4 microSD card.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJ_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
FLITE_COMP="$PROJ_DIR/components/flite"
FLITE_SRC="$FLITE_COMP/flite_src"
OUT_ROOT="${1:-$PROJ_DIR/sdcard_models}"
OUT_TTS="$OUT_ROOT/models/tts"

if [ ! -f "$FLITE_SRC/include/flite.h" ]; then
    echo "Cloning festvox/flite v2.2 into $FLITE_SRC..."
    git clone --depth 1 --branch v2.2 https://github.com/festvox/flite.git "$FLITE_SRC"
fi

mkdir -p "$OUT_TTS"
TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

cat > "$TMP_DIR/export_voices.c" << 'EOF'
#include <stdio.h>
#include <string.h>
#include "flite_esp.h"

cst_voice *register_cmu_us_slt(const char *voxdir);
cst_voice *register_cmu_us_rms(const char *voxdir);

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <out_tts_dir>\n", argv[0]);
        return 1;
    }
    flite_esp_init();
    char path[512];

    cst_voice *slt = register_cmu_us_slt(NULL);
    snprintf(path, sizeof(path), "%s/cmu_us_slt.flitevox", argv[1]);
    if (flite_voice_dump(slt, path) != 1) {
        fprintf(stderr, "Failed to dump %s\n", path);
        return 1;
    }
    printf("Exported %s\n", path);

    cst_voice *rms = register_cmu_us_rms(NULL);
    snprintf(path, sizeof(path), "%s/cmu_us_rms.flitevox", argv[1]);
    if (flite_voice_dump(rms, path) != 1) {
        fprintf(stderr, "Failed to dump %s\n", path);
        return 1;
    }
    printf("Exported %s\n", path);
    return 0;
}
EOF

SRCS=(
    "$FLITE_COMP/cst_alloc_esp.c"
    "$FLITE_COMP/cst_mmap_esp.c"
    "$FLITE_COMP/flite_esp.c"
    "$TMP_DIR/export_voices.c"
    "$FLITE_SRC/lang/cmu_us_slt/cmu_us_slt.c"
    "$FLITE_SRC/lang/cmu_us_slt/cmu_us_slt_cg.c"
    "$FLITE_SRC/lang/cmu_us_slt/cmu_us_slt_cg_durmodel.c"
    "$FLITE_SRC/lang/cmu_us_slt/cmu_us_slt_cg_f0_trees.c"
    "$FLITE_SRC/lang/cmu_us_slt/cmu_us_slt_cg_phonestate.c"
    "$FLITE_SRC/lang/cmu_us_slt/cmu_us_slt_cg_single_mcep_trees.c"
    "$FLITE_SRC/lang/cmu_us_slt/cmu_us_slt_cg_single_params.c"
    "$FLITE_SRC/lang/cmu_us_slt/cmu_us_slt_spamf0_accent.c"
    "$FLITE_SRC/lang/cmu_us_slt/cmu_us_slt_spamf0_accent_params.c"
    "$FLITE_SRC/lang/cmu_us_slt/cmu_us_slt_spamf0_phrase.c"
    "$FLITE_SRC/lang/cmu_us_rms/cmu_us_rms.c"
    "$FLITE_SRC/lang/cmu_us_rms/cmu_us_rms_cg.c"
    "$FLITE_SRC/lang/cmu_us_rms/cmu_us_rms_cg_durmodel.c"
    "$FLITE_SRC/lang/cmu_us_rms/cmu_us_rms_cg_f0_trees.c"
    "$FLITE_SRC/lang/cmu_us_rms/cmu_us_rms_cg_phonestate.c"
    "$FLITE_SRC/lang/cmu_us_rms/cmu_us_rms_cg_single_mcep_trees.c"
    "$FLITE_SRC/lang/cmu_us_rms/cmu_us_rms_cg_single_params.c"
    "$FLITE_SRC/lang/cmu_us_rms/cmu_us_rms_spamf0_accent.c"
    "$FLITE_SRC/lang/cmu_us_rms/cmu_us_rms_spamf0_accent_params.c"
    "$FLITE_SRC/lang/cmu_us_rms/cmu_us_rms_spamf0_phrase.c"
)

while IFS= read -r line; do
    if [[ "$line" == *'${FLITE_SRC_DIR}/'*'.c"'* ]]; then
        p=$(echo "$line" | sed -E 's/.*"(\$\{FLITE_SRC_DIR\}\/[^"]+\.c)".*/\1/' | sed "s|\${FLITE_SRC_DIR}|$FLITE_SRC|")
        SRCS+=("$p")
    fi
done < "$FLITE_COMP/CMakeLists.txt"

echo "Building Flite voice exporter..."
cc -O2 -DCST_NO_SOCKETS=1 -DCST_AUDIO_NONE=1 \
    -I"$FLITE_COMP" \
    -I"$FLITE_SRC/include" \
    -I"$FLITE_SRC/lang/usenglish" \
    -I"$FLITE_SRC/lang/cmulex" \
    -I"$FLITE_SRC/lang/cmu_grapheme_lang" \
    -I"$FLITE_SRC/lang/cmu_grapheme_lex" \
    -I"$FLITE_SRC/src/audio" \
    -I"$FLITE_SRC/src/cg" \
    -I"$FLITE_SRC/src/wavesynth" \
    -I"$FLITE_SRC/lang/cmu_us_kal" \
    -I"$FLITE_SRC/lang/cmu_us_slt" \
    -I"$FLITE_SRC/lang/cmu_us_rms" \
    -Wno-unused-variable -Wno-unused-function -Wno-sign-compare -Wno-char-subscripts \
    "${SRCS[@]}" -lm -o "$TMP_DIR/export_voices"

"$TMP_DIR/export_voices" "$OUT_TTS"
ls -lh "$OUT_TTS"/*.flitevox
