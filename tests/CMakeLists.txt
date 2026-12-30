find_package(Python3 REQUIRED COMPONENTS Interpreter)
foreach(check errors opt comptime)
    add_test(NAME quant_${check}
        COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/scripts/check_${check}.py)
    set_tests_properties(quant_${check} PROPERTIES
        WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
        ENVIRONMENT "QU=$<TARGET_FILE:qu>")
endforeach()

add_test(NAME quant_module_paths
    COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/scripts/check_module_paths.py
            $<TARGET_FILE:qud>)
