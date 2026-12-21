function(mokz_configure_test_target target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /utf-8 /W4 /permissive- /EHsc /Zc:__cplusplus)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    add_test(NAME ${target} COMMAND ${target})
endfunction()

if(MOKZ_BUILD_CORE)
    function(mokz_add_core_test target source)
        add_executable(${target} ${source})
        target_link_libraries(${target} PRIVATE mokz_core)
        mokz_configure_test_target(${target})
    endfunction()

    mokz_add_core_test(test_format_layout test_format_layout.cpp)
    mokz_add_core_test(test_romaji_kana test_romaji_kana.cpp)
    mokz_add_core_test(test_dual_buffer test_dual_buffer.cpp)
    mokz_add_core_test(test_stage1_en_ja_lattice test_stage1_en_ja_lattice.cpp)
    mokz_add_core_test(test_stage5_ux_and_bio test_stage5_ux_and_bio.cpp)
    mokz_add_core_test(test_stage6_reranker_ab test_stage6_reranker_ab.cpp)
    mokz_add_core_test(test_mokz_session test_mokz_session.cpp)
    mokz_add_core_test(test_mokz_session_navigation test_mokz_session_navigation.cpp)
    mokz_add_core_test(test_mokz_session_state_transitions test_mokz_session_state_transitions.cpp)
    mokz_add_core_test(test_number_and_symbol test_number_and_symbol.cpp)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        target_compile_options(test_number_and_symbol PRIVATE -Wstack-usage=8192)
    endif()
    mokz_add_core_test(test_node_scoring test_node_scoring.cpp)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        target_compile_options(test_node_scoring PRIVATE -Wstack-usage=8192)
    endif()
    mokz_add_core_test(test_english_noun_boundary test_english_noun_boundary.cpp)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        target_compile_options(test_english_noun_boundary PRIVATE -Wstack-usage=8192)
    endif()
    mokz_add_core_test(test_viterbi_mt test_viterbi_mt.cpp)

    # Phase 1: config.ini パーサー / learning・user_dict フック / mokz config CLI テスト
    mokz_add_core_test(test_config_and_cli test_config_and_cli.cpp)
    if(MOKZ_BUILD_CONFIG_CLI)
        target_compile_definitions(test_config_and_cli PRIVATE
            MOKZ_CLI_EXE_PATH="$<TARGET_FILE:mokz_cli>"
        )
        add_dependencies(test_config_and_cli mokz_cli)
    endif()
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        target_compile_options(test_config_and_cli PRIVATE -Wstack-usage=8192)
    endif()

    # Phase 3: msime テーブル差分 / ε 0 文字待機脱出 / user_dict.tsv ローダー回帰テスト
    mokz_add_core_test(test_phase3_msime_and_user_dict test_phase3_msime_and_user_dict.cpp)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        target_compile_options(test_phase3_msime_and_user_dict PRIVATE -Wstack-usage=8192)
    endif()

    # Issue #34: Linux フロントエンド（IBus / Fcitx5）の境界ガード・IC 分離ロジック単体テスト（全 OS 共通実行）
    add_executable(test_linux_frontend_guards test_linux_frontend_guards.cpp)
    target_include_directories(test_linux_frontend_guards PRIVATE "${CMAKE_SOURCE_DIR}/frontends/ibus")
    target_link_libraries(test_linux_frontend_guards PRIVATE mokz_core)
    mokz_configure_test_target(test_linux_frontend_guards)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        target_compile_options(test_linux_frontend_guards PRIVATE -Wstack-usage=8192)
    endif()
endif()

if(MOKZ_BUILD_IPC)
    # mokz_core に依存しない独立テスト（Linux / Windows x64 / Windows x86 全環境で実行可能）
    add_executable(test_ipc_protocol test_ipc_protocol.cpp)
    target_link_libraries(test_ipc_protocol PRIVATE mokz_ipc)
    mokz_configure_test_target(test_ipc_protocol)

    # TSF キー変換・OnTestKeyDown ミラーキャッシュ・候補ウィンドウ配置クランプの単体テスト
    add_executable(test_tsf_logic test_tsf_logic.cpp)
    target_link_libraries(test_tsf_logic PRIVATE mokz_tsf_logic)
    mokz_configure_test_target(test_tsf_logic)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        target_compile_options(test_tsf_logic PRIVATE -Wstack-usage=8192)
    endif()
endif()

if(MOKZ_BUILD_CORE AND MOKZ_BUILD_IPC)
    # サーバーセッション管理・ディスパッチャ・並列変換・構造化ログの統合テスト（Linux / Win x64）
    add_executable(test_server_session test_server_session.cpp)
    target_link_libraries(test_server_session PRIVATE mokz_server_core mokz_tsf_logic)
    mokz_configure_test_target(test_server_session)

    # 第8段: GitHub Issues (#1..#15) および Windows TSF/UI・Stage5/6 連携回帰テスト
    add_executable(test_issue_regressions test_issue_regressions.cpp)
    target_link_libraries(test_issue_regressions PRIVATE mokz_server_core mokz_tsf_logic mokz_core)
    mokz_configure_test_target(test_issue_regressions)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        target_compile_options(test_issue_regressions PRIVATE -Wstack-usage=8192)
    endif()

    # Phase 4: 起動時 config.ini / user_dict.tsv 明示ロード & mtime ホットリロード回帰テスト
    add_executable(test_phase4_hot_reload test_phase4_hot_reload.cpp)
    target_link_libraries(test_phase4_hot_reload PRIVATE mokz_server_core mokz_core)
    mokz_configure_test_target(test_phase4_hot_reload)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        target_compile_options(test_phase4_hot_reload PRIVATE -Wstack-usage=8192)
    endif()
endif()

if(MOKZ_IBUS_ENABLED AND MOKZ_BUILD_CORE)
    # IBus キー変換単体テスト＆ヘッドレス E2E 結合テスト（IBus デーモン不要）
    add_executable(test_ibus_frontend test_ibus_frontend.cpp)
    target_link_libraries(test_ibus_frontend PRIVATE mokz_ibus_key_translator mokz_core)
    mokz_configure_test_target(test_ibus_frontend)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        target_compile_options(test_ibus_frontend PRIVATE -Wstack-usage=8192)
    endif()
endif()
