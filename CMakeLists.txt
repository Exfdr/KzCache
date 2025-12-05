# 设置最低 CMake 版本要求
cmake_minimum_required(VERSION 3.10)

# 设置项目名称
project(KzCacheSystem)

# 设置 C++ 标准
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED True)

# 指定源文件目录下的所有 .cpp 文件
file(GLOB SOURCES "*.cpp")

if(WIN32)
    # 如果是 Windows 平台
    # 判断使用的是 MSVC (Visual Studio) 还是 MinGW (GCC/Clang)
    if(MSVC)
        # MSVC 强制源码和执行字符集都为 UTF-8
        add_compile_options(/utf-8)
    else()
        # MinGW/GCC 强制执行字符集为 UTF-8 (源码默认通常就是 UTF-8)
        add_compile_options(-fexec-charset=UTF-8)
    endif()
endif()

# 设置目标可执行文件
add_executable(main ${SOURCES})

# 清理中间的 .o 文件
set_target_properties(main PROPERTIES CLEAN_DIRECT_OUTPUT 1)

# 额外的编译选项（可根据需要启用）
# target_compile_options(main PRIVATE -Wall -Wextra -O2)