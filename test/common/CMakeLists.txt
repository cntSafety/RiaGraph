add_riag_test(types_test
        hash_test.cpp
        alp_encode_test.cpp
        assert_clause_test.cpp
        int128_test.cpp
        uint128_test.cpp
        date_test.cpp
        enum_to_string_test.cpp
        extension_proxy_test.cpp
        extension_ca_cert_test.cpp
        interval_test.cpp
        null_mask_test.cpp
        namespace_set_test.cpp
        namespace_parser_test.cpp
        namespace_execution_test.cpp
        string_test.cpp
        struct_type_test.cpp
        time_test.cpp
        timestamp_test.cpp
        vfs_test.cpp
        boolean_filter_test.cpp
        simd_filter_test.cpp
        timer_test.cpp
        antlr_interval_set_test.cpp
        parser_input_test.cpp
)

# The vendored glob is header-only and calls RE2 directly; the test links both itself rather
# than relying on what the shared library exports.
add_riag_test(glob_test glob_test.cpp)
target_link_libraries(glob_test PRIVATE Glob re2)
