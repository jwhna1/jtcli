add_library(hui_foundation STATIC src/foundation.cpp)
add_library(hui::foundation ALIAS hui_foundation)

target_include_directories(hui_foundation PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
hui_configure_target(hui_foundation)
