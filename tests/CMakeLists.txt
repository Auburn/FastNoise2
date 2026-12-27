CPMAddPackage(
    NAME benchmark
    GITHUB_REPOSITORY google/benchmark
    VERSION 1.9.5
    EXCLUDE_FROM_ALL YES
    OPTIONS
        "BENCHMARK_ENABLE_TESTING OFF"
        "BENCHMARK_ENABLE_WERROR OFF"
)

add_executable(FastNoiseBenchmark 
    "FastNoiseBenchmark.cpp"
)

target_link_libraries(FastNoiseBenchmark
    FastNoise
    benchmark::benchmark
)


add_executable(FastNoiseCpp11Test
    "FastNoiseCpp11Include.cpp"
)

set_target_properties(FastNoiseCpp11Test PROPERTIES CXX_STANDARD 11)

target_link_libraries(FastNoiseCpp11Test
    FastNoise
)


add_executable(FastNoiseConsistency
    "FastNoiseConsistency.cpp"
)

target_link_libraries(FastNoiseConsistency
    FastNoise
)

if(FASTNOISE2_STRICT_FP)
    target_compile_definitions(FastNoiseConsistency PRIVATE FASTNOISE_STRICT_FP)
endif()

add_test(NAME FastNoiseConsistency COMMAND FastNoiseConsistency)
