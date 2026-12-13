cmake_minimum_required(VERSION 3.22)
# Rexture alignment on the CPU (NEON): the same flow as the GPU's alignment levels, for frames aligned while the GPU
# merges earlier ones. The sources are the prototype's (NEON intrinsics, arm64 only); warnings stay off until they are cleaned.
add_library(raw_align_cpu STATIC src/full.cpp src/RextureCpuAligner.cpp)
target_include_directories(raw_align_cpu PUBLIC include PRIVATE src)
target_compile_features(raw_align_cpu PUBLIC cxx_std_17)
target_compile_options(raw_align_cpu PRIVATE -O3 -Wno-error -w)
find_package(Threads REQUIRED)
target_link_libraries(raw_align_cpu PUBLIC Threads::Threads)
if(RAW_GPU_PIPELINE_BUILD_TESTS)
  add_executable(rexture_cpu_aligner_test tests/rexture_cpu_aligner_test.cpp)
  target_link_libraries(rexture_cpu_aligner_test PRIVATE raw_align_cpu)
  add_test(NAME rexture_cpu_aligner_test COMMAND rexture_cpu_aligner_test)
endif()
