# jtcli 单元测试 — 纯函数兜底:JSON 字段解析(connection_store)、/proc 数值
# 抽取(remote_monitor)。沿用 jtUI 自带 hand-rolled EXPECT_TRUE/EXPECT_EQ
# 风格,不引入 GoogleTest 依赖(项目铁律:不引入大依赖)。

add_executable(jtcli_unit_tests jtcli_unit_tests.cpp
                                 # 被测函数所在的非 header-only 翻译单元
                                 # 没有(纯解析都 inline 在 header),所以
                                 # tests 自身的 cpp 一个就够。
)

# tests 只测纯函数,理论上不需要 jtui 链接。但 connection_parsers.hpp
# 间接 include connection_store.hpp 拿 AuthMethod / Connection,而后者
# 通过 jtui/jtui.hpp 间接拉一票模板。最简办法是 link jtui::api。
target_link_libraries(jtcli_unit_tests PRIVATE jtui::api)

# tests 需要 see src/app/*.hpp。
target_include_directories(jtcli_unit_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/src)

if(MSVC)
    target_compile_options(jtcli_unit_tests PRIVATE /utf-8)
endif()

target_compile_features(jtcli_unit_tests PRIVATE cxx_std_20)

add_test(NAME jtcli_unit_tests COMMAND jtcli_unit_tests)
