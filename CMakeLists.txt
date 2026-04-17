cmake_minimum_required(VERSION 3.10)
project(SYNC_Serverc CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/bin)

add_executable(${PROJECT_NAME}
    src/main.cpp
   src/FileSyncServer.cpp
  
)

target_include_directories(${PROJECT_NAME} PRIVATE
    include
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

if(WIN32)
    target_link_libraries(${PROJECT_NAME} PRIVATE ws2_32)
endif()


if(WIN32 AND MINGW)
    # 查找MinGW的运行时DLL
    find_program(MINGW_GCC NAMES gcc.exe PATHS 
        "C:/Users/YDY/AppData/Local/Programs/Microsoft VS Code/mingw64/bin"
        "C:/msys64/mingw64/bin"
        "C:/MinGW/bin"
        ENV PATH
    )
    
    if(MINGW_GCC)
        # 获取MinGW安装目录
        get_filename_component(MINGW_BIN_DIR ${MINGW_GCC} DIRECTORY)
        
        # 定义需要复制的DLL
        set(MINGW_DLLS
            "${MINGW_BIN_DIR}/libgcc_s_seh-1.dll"
            "${MINGW_BIN_DIR}/libstdc++-6.dll"
            "${MINGW_BIN_DIR}/libwinpthread-1.dll"
        )
        
        # 添加自定义目标来复制DLL
        add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
        )
        
        # 复制每个DLL
        foreach(DLL ${MINGW_DLLS})
            if(EXISTS ${DLL})
                add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${DLL}"
                    "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
                    COMMENT "Copying ${DLL}"
                )
            endif()
        endforeach()
        
        message(STATUS "MinGW DLLs will be copied from: ${MINGW_BIN_DIR}")
    else()
        message(WARNING "MinGW GCC not found. DLLs will not be copied automatically.")
    endif()
endif()