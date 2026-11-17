# WHOLE_ARCHIVE: constructor-registered TEST_CASEs in auto_tune_test.c must not
# be dropped by the linker (nothing references their symbols by name)
idf_component_register(SRCS "unit_test_all.c" "auto_tune_test.c" "../../main/thermal/auto_tune_decide.c"
                    WHOLE_ARCHIVE
                    INCLUDE_DIRS "." "../../main/thermal")
