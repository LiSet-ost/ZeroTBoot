cmake_minimum_required(VERSION 3.12)
project(ZeroTBoot C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)

# 平台无关核心基座静态库（可直接被任意嵌入式工程引用）
add_library(zerotboot_core STATIC
    core/ztb_boot.c
    core/ztb_upgrade.c
    core/ztb_crc32.c
    core/ztb_sha256.c
    core/ztb_diff.c
    core/ztb_plat_defaults.c
)
target_include_directories(zerotboot_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/core)

if(MSVC)
    target_compile_options(zerotboot_core PRIVATE /W4)
else()
    target_compile_options(zerotboot_core PRIVATE -Wall -Wextra -Werror)
endif()

# 通用自同步相位锚定物理断电注入控制器核心库（平台无关）
add_library(zerotboot_pl_ctrl STATIC
    testbench/ztb_pl_ctrl.c
)
target_include_directories(zerotboot_pl_ctrl PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/testbench)

if(MSVC)
    target_compile_options(zerotboot_pl_ctrl PRIVATE /W4)
else()
    target_compile_options(zerotboot_pl_ctrl PRIVATE -Wall -Wextra -Werror)
endif()

# PC 模拟自测可执行程序（默认开启，可零硬件依赖验证全部核心特性）
option(ZTB_BUILD_PC_SIM_TEST "Build PC simulation self-test" ON)
if(ZTB_BUILD_PC_SIM_TEST)
    add_executable(ztb_pc_sim_test
        examples/pc_sim_test.c
        ports/pc_sim/ztb_flash_port.c
    )
    target_include_directories(ztb_pc_sim_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/core
        ${CMAKE_CURRENT_SOURCE_DIR}/ports/pc_sim
    )
    target_link_libraries(ztb_pc_sim_test PRIVATE zerotboot_core)

    enable_testing()
    add_test(NAME pc_sim_self_test COMMAND ztb_pc_sim_test)
endif()
