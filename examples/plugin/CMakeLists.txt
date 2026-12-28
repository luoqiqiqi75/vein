cmake_minimum_required(VERSION 3.20)
project(ve_job LANGUAGES CXX)

find_package(Vein CONFIG REQUIRED)
add_library(ve_job MODULE job.cpp)
target_link_libraries(ve_job PRIVATE Vein::ve)
ve_collect_resources(ve_job "${CMAKE_CURRENT_SOURCE_DIR}" PREFIX example)
