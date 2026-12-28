if(NOT EXISTS "${DATA_DIR}/stratagems.json")
    file(MAKE_DIRECTORY "${DATA_DIR}")
    file(COPY_FILE "${CMAKE_CURRENT_LIST_DIR}/../data/stratagems.json" "${DATA_DIR}/stratagems.json")
endif()
