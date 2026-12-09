# Task-shaped examples (examples/tasks/<name>.cpp): complete programs that use only public headers,
# check their own results and are run by ctest as nano_lance_example_task_<name> (label "example").
# Included from the root CMakeLists.txt with the tests (NANOLANCE_BUILD_TESTS).

foreach(_nl_task IN ITEMS external_payloads filtered_read versions scalar_index vector_search full_text_search
                          arrow_stream untrusted_read)
    add_executable(nano_lance_example_task_${_nl_task} examples/tasks/${_nl_task}.cpp)
    target_compile_features(nano_lance_example_task_${_nl_task} PRIVATE cxx_std_20)
    target_link_libraries(nano_lance_example_task_${_nl_task} PRIVATE nanolance)
    add_test(NAME nano_lance_example_task_${_nl_task} COMMAND $<TARGET_FILE:nano_lance_example_task_${_nl_task}>)
    set_tests_properties(nano_lance_example_task_${_nl_task} PROPERTIES LABELS "example")
endforeach()
