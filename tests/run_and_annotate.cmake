execute_process(
    COMMAND "${TEST_EXE}"
    OUTPUT_VARIABLE test_out
    ERROR_VARIABLE test_err
    RESULT_VARIABLE test_rc
)
if(NOT test_rc EQUAL 0)
    string(REPLACE "\n" "%0A" test_out_esc "${test_out}")
    string(REPLACE "\n" "%0A" test_err_esc "${test_err}")
    message("::error::${TEST_NAME} rc=${test_rc} out=${test_out_esc} err=${test_err_esc}")
    message(FATAL_ERROR "${TEST_NAME} failed")
endif()
