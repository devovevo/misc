cmake_minimum_required(VERSION 3.10)
project(ClientServerTest LANGUAGES C)

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)

add_library(common OBJECT common.c)

add_executable(client client.c)
add_executable(server server.c)

target_link_libraries(client PRIVATE common)
target_link_libraries(server PRIVATE common)
