set(FLITE_SRC_DIR "${CMAKE_CURRENT_LIST_DIR}/flite_src")

if(NOT EXISTS "${FLITE_SRC_DIR}/include/flite.h")
    message(STATUS "Fetching CMU Flite v2.2 into ${FLITE_SRC_DIR}...")
    find_package(Git REQUIRED)
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" clone --depth 1 --branch v2.2 https://github.com/festvox/flite.git "${FLITE_SRC_DIR}"
        RESULT_VARIABLE _flite_git_rc
    )
    if(NOT _flite_git_rc EQUAL 0)
        message(FATAL_ERROR "Failed to clone festvox/flite v2.2 (rc=${_flite_git_rc})")
    endif()
endif()

set(FLITE_SRCS
    # ESP-IDF PSRAM allocator, mmap-free loader & language registration
    "cst_alloc_esp.c"
    "cst_mmap_esp.c"
    "flite_esp.c"

    # src/utils (replacing cst_alloc.c & cst_mmap_*.c with ESP versions)
    "${FLITE_SRC_DIR}/src/utils/cst_args.c"
    "${FLITE_SRC_DIR}/src/utils/cst_endian.c"
    "${FLITE_SRC_DIR}/src/utils/cst_error.c"
    "${FLITE_SRC_DIR}/src/utils/cst_features.c"
    "${FLITE_SRC_DIR}/src/utils/cst_file_stdio.c"
    "${FLITE_SRC_DIR}/src/utils/cst_socket.c"
    "${FLITE_SRC_DIR}/src/utils/cst_string.c"
    "${FLITE_SRC_DIR}/src/utils/cst_tokenstream.c"
    "${FLITE_SRC_DIR}/src/utils/cst_url.c"
    "${FLITE_SRC_DIR}/src/utils/cst_val.c"
    "${FLITE_SRC_DIR}/src/utils/cst_val_const.c"
    "${FLITE_SRC_DIR}/src/utils/cst_val_user.c"
    "${FLITE_SRC_DIR}/src/utils/cst_wchar.c"

    # src/audio (null backend + streaming callback support)
    "${FLITE_SRC_DIR}/src/audio/au_none.c"
    "${FLITE_SRC_DIR}/src/audio/au_streaming.c"
    "${FLITE_SRC_DIR}/src/audio/audio.c"

    # src/hrg
    "${FLITE_SRC_DIR}/src/hrg/cst_ffeature.c"
    "${FLITE_SRC_DIR}/src/hrg/cst_item.c"
    "${FLITE_SRC_DIR}/src/hrg/cst_rel_io.c"
    "${FLITE_SRC_DIR}/src/hrg/cst_relation.c"
    "${FLITE_SRC_DIR}/src/hrg/cst_utterance.c"

    # src/lexicon
    "${FLITE_SRC_DIR}/src/lexicon/cst_lexicon.c"
    "${FLITE_SRC_DIR}/src/lexicon/cst_lts.c"
    "${FLITE_SRC_DIR}/src/lexicon/cst_lts_rewrites.c"

    # src/regex
    "${FLITE_SRC_DIR}/src/regex/cst_regex.c"
    "${FLITE_SRC_DIR}/src/regex/regexp.c"
    "${FLITE_SRC_DIR}/src/regex/regsub.c"

    # src/speech
    "${FLITE_SRC_DIR}/src/speech/cst_lpcres.c"
    "${FLITE_SRC_DIR}/src/speech/cst_track.c"
    "${FLITE_SRC_DIR}/src/speech/cst_track_io.c"
    "${FLITE_SRC_DIR}/src/speech/cst_wave.c"
    "${FLITE_SRC_DIR}/src/speech/cst_wave_io.c"
    "${FLITE_SRC_DIR}/src/speech/cst_wave_utils.c"
    "${FLITE_SRC_DIR}/src/speech/g721.c"
    "${FLITE_SRC_DIR}/src/speech/g723_24.c"
    "${FLITE_SRC_DIR}/src/speech/g723_40.c"
    "${FLITE_SRC_DIR}/src/speech/g72x.c"
    "${FLITE_SRC_DIR}/src/speech/rateconv.c"

    # src/stats
    "${FLITE_SRC_DIR}/src/stats/cst_cart.c"
    "${FLITE_SRC_DIR}/src/stats/cst_ss.c"
    "${FLITE_SRC_DIR}/src/stats/cst_viterbi.c"

    # src/synth
    "${FLITE_SRC_DIR}/src/synth/cst_ffeatures.c"
    "${FLITE_SRC_DIR}/src/synth/cst_phoneset.c"
    "${FLITE_SRC_DIR}/src/synth/cst_ssml.c"
    "${FLITE_SRC_DIR}/src/synth/cst_synth.c"
    "${FLITE_SRC_DIR}/src/synth/cst_utt_utils.c"
    "${FLITE_SRC_DIR}/src/synth/cst_voice.c"
    "${FLITE_SRC_DIR}/src/synth/flite.c"

    # src/wavesynth
    "${FLITE_SRC_DIR}/src/wavesynth/cst_clunits.c"
    "${FLITE_SRC_DIR}/src/wavesynth/cst_diphone.c"
    "${FLITE_SRC_DIR}/src/wavesynth/cst_reflpc.c"
    "${FLITE_SRC_DIR}/src/wavesynth/cst_sigpr.c"
    "${FLITE_SRC_DIR}/src/wavesynth/cst_sts.c"
    "${FLITE_SRC_DIR}/src/wavesynth/cst_units.c"

    # src/cg (ClusterGen engine + .flitevox SD-card loader)
    "${FLITE_SRC_DIR}/src/cg/cst_cg.c"
    "${FLITE_SRC_DIR}/src/cg/cst_cg_dump_voice.c"
    "${FLITE_SRC_DIR}/src/cg/cst_cg_load_voice.c"
    "${FLITE_SRC_DIR}/src/cg/cst_cg_map.c"
    "${FLITE_SRC_DIR}/src/cg/cst_mlpg.c"
    "${FLITE_SRC_DIR}/src/cg/cst_mlsa.c"
    "${FLITE_SRC_DIR}/src/cg/cst_spamf0.c"
    "${FLITE_SRC_DIR}/src/cg/cst_vc.c"

    # lang/usenglish
    "${FLITE_SRC_DIR}/lang/usenglish/us_aswd.c"
    "${FLITE_SRC_DIR}/lang/usenglish/us_dur_stats.c"
    "${FLITE_SRC_DIR}/lang/usenglish/us_durz_cart.c"
    "${FLITE_SRC_DIR}/lang/usenglish/us_expand.c"
    "${FLITE_SRC_DIR}/lang/usenglish/us_f0_model.c"
    "${FLITE_SRC_DIR}/lang/usenglish/us_f0lr.c"
    "${FLITE_SRC_DIR}/lang/usenglish/us_ffeatures.c"
    "${FLITE_SRC_DIR}/lang/usenglish/us_gpos.c"
    "${FLITE_SRC_DIR}/lang/usenglish/us_int_accent_cart.c"
    "${FLITE_SRC_DIR}/lang/usenglish/us_int_tone_cart.c"
    "${FLITE_SRC_DIR}/lang/usenglish/us_nums_cart.c"
    "${FLITE_SRC_DIR}/lang/usenglish/us_phoneset.c"
    "${FLITE_SRC_DIR}/lang/usenglish/us_phrasing_cart.c"
    "${FLITE_SRC_DIR}/lang/usenglish/us_pos_cart.c"
    "${FLITE_SRC_DIR}/lang/usenglish/us_text.c"
    "${FLITE_SRC_DIR}/lang/usenglish/usenglish.c"

    # lang/cmulex
    "${FLITE_SRC_DIR}/lang/cmulex/cmu_lex.c"
    "${FLITE_SRC_DIR}/lang/cmulex/cmu_lex_data.c"
    "${FLITE_SRC_DIR}/lang/cmulex/cmu_lex_entries.c"
    "${FLITE_SRC_DIR}/lang/cmulex/cmu_lts_model.c"
    "${FLITE_SRC_DIR}/lang/cmulex/cmu_lts_rules.c"
    "${FLITE_SRC_DIR}/lang/cmulex/cmu_postlex.c"

    # lang/cmu_grapheme_lang + cmu_grapheme_lex (multilingual .flitevox support)
    "${FLITE_SRC_DIR}/lang/cmu_grapheme_lang/cmu_grapheme_lang.c"
    "${FLITE_SRC_DIR}/lang/cmu_grapheme_lang/cmu_grapheme_phoneset.c"
    "${FLITE_SRC_DIR}/lang/cmu_grapheme_lang/cmu_grapheme_phrasing_cart.c"
    "${FLITE_SRC_DIR}/lang/cmu_grapheme_lex/cmu_grapheme_lex.c"
    "${FLITE_SRC_DIR}/lang/cmu_grapheme_lex/grapheme_unitran_tables.c"

    # Built-in diphone voice (works offline without SD card)
    "${FLITE_SRC_DIR}/lang/cmu_us_kal/cmu_us_kal.c"
    "${FLITE_SRC_DIR}/lang/cmu_us_kal/cmu_us_kal_diphone.c"
    "${FLITE_SRC_DIR}/lang/cmu_us_kal/cmu_us_kal_lpc.c"
    "${FLITE_SRC_DIR}/lang/cmu_us_kal/cmu_us_kal_res.c"
    "${FLITE_SRC_DIR}/lang/cmu_us_kal/cmu_us_kal_residx.c"
    "${FLITE_SRC_DIR}/lang/cmu_us_kal/cmu_us_kal_ressize.c"
)

idf_component_register(
    SRCS ${FLITE_SRCS}
    INCLUDE_DIRS
        "."
        "${FLITE_SRC_DIR}/include"
        "${FLITE_SRC_DIR}/lang/usenglish"
        "${FLITE_SRC_DIR}/lang/cmulex"
        "${FLITE_SRC_DIR}/lang/cmu_grapheme_lang"
        "${FLITE_SRC_DIR}/lang/cmu_grapheme_lex"
    PRIV_INCLUDE_DIRS
        "${FLITE_SRC_DIR}/src/audio"
        "${FLITE_SRC_DIR}/src/cg"
        "${FLITE_SRC_DIR}/src/wavesynth"
        "${FLITE_SRC_DIR}/lang/cmu_us_kal"
)

target_compile_definitions(${COMPONENT_LIB} PUBLIC
    CST_NO_SOCKETS=1
    CST_AUDIO_NONE=1
)

target_compile_options(${COMPONENT_LIB} PRIVATE
    -Wno-error
    -Wno-unused-variable
    -Wno-unused-function
    -Wno-unused-but-set-variable
    -Wno-unused-const-variable
    -Wno-sign-compare
    -Wno-char-subscripts
    -Wno-parentheses
    -Wno-implicit-fallthrough
    -Wno-format
    -Wno-format-overflow
    -Wno-format-truncation
    -Wno-maybe-uninitialized
    -Wno-pointer-sign
    -Wno-stringop-overflow
    -Wno-misleading-indentation
    -Wno-dangling-else
    -Wno-return-type
    -Wno-incompatible-pointer-types
    -Wno-int-conversion
)
