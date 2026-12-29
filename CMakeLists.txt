# Учебный проект: CMake формирует отдельные исполняемые файлы
# для независимых процессов, а не объединяет main() в одну программу.
cmake_minimum_required(VERSION 3.16)
project(TaskNotifyExamples LANGUAGES CXX)
# Единый стандарт C++ для обеих операционных систем.
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# Получаем системные флаги/библиотеки потоков (например, -pthread).
find_package(Threads REQUIRED)
# Header-only модуль: INTERFACE передаёт потребителям путь к заголовку
# и зависимости, но не создаёт отдельную объектную или статическую библиотеку.
add_library(TaskNotify INTERFACE)
target_include_directories(TaskNotify INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(TaskNotify INTERFACE Threads::Threads)
# Два самостоятельных процесса используют один и тот же заголовок.
foreach(example driver ins)
  add_executable(${example} examples/${example}.cpp)
  target_link_libraries(${example} PRIVATE TaskNotify)
endforeach()
# Тест задержек использует POSIX fork/mmap и CLOCK_MONOTONIC_RAW,
# поэтому собирается только на Linux.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(latency examples/latency.cpp)
  target_link_libraries(latency PRIVATE TaskNotify rt)
endif()
