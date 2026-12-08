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
    mokz_add_core_test(test_number_and_symbol test_number_and_symbol.cpp)
    mokz_add_core_test(test_viterbi_mt test_viterbi_mt.cpp)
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
