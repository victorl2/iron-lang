if(Python3_EXECUTABLE)
    # The documentation that ships (#3247): what the build tree has, what an
    # install and install.sh give, that each check fails on a deliberate
    # break, and that the programs of the diagnostic entries, the cards and
    # AGENTS.md compile and run. The other documents that ship are compiled
    # by scripts/check_doc_examples.sh (the Doc Test workflow).
    add_test(NAME shipped_docs
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/check_shipped_docs.py
            $<TARGET_FILE:iron> $<TARGET_FILE:ironc>)
    add_test(NAME shipped_docs_install
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/shipped_docs/install.py
            ${CMAKE_COMMAND} ${CMAKE_BINARY_DIR} $<TARGET_FILE:iron> $<TARGET_FILE:ironc>)
    add_test(NAME shipped_docs_breaks
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/shipped_docs/breaks.py
            $<TARGET_FILE:iron> $<TARGET_FILE:ironc>)
    set_tests_properties(shipped_docs shipped_docs_install shipped_docs_breaks PROPERTIES
        LABELS "docs;integration" TIMEOUT 300)
    set_tests_properties(shipped_docs_breaks PROPERTIES PROCESSORS 4)
    if(NOT WIN32)
        add_test(NAME shipped_docs_programs
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/shipped_docs/programs.py
                $<TARGET_FILE:iron>)
        set_tests_properties(shipped_docs_programs PROPERTIES
            LABELS "docs;integration" PROCESSORS 4 TIMEOUT 600)
    endif()
endif()
