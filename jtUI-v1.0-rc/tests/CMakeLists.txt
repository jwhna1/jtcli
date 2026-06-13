add_executable(hui_unit_tests unit_tests.cpp)

target_link_libraries(
    hui_unit_tests
    PRIVATE
        hui::foundation
        hui::object
        hui::property
        hui::theme
        hui::event
        hui::app
        hui::widgets_basic
        hui::widgets_common
        hui::widgets_media
)

# RealtimeSource 多线程测试用 std::thread。Linux 下需要 -pthread。
find_package(Threads REQUIRED)
target_link_libraries(hui_unit_tests PRIVATE Threads::Threads)

hui_configure_target(hui_unit_tests)

add_test(NAME hui_unit_tests COMMAND hui_unit_tests)
