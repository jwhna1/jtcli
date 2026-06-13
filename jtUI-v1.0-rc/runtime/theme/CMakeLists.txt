add_library(
    hui_theme STATIC
    src/theme.cpp
    src/tokens_dark.cpp
    src/tokens_light.cpp
)
add_library(hui::theme ALIAS hui_theme)

target_include_directories(hui_theme PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(hui_theme PUBLIC hui::foundation hui::property)
hui_configure_target(hui_theme)
