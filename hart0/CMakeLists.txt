# beat-hart0: hart 0 of Beatnux.  Starts hart 1 (OpenSBI, then Linux) and,
# from M2 on, serves it: screen, disks, network.
cmake_minimum_required(VERSION 3.22)
# The board's drivers (screen, keyboard, SD card, USB keyboard) are in components/board.
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(beat-hart0)
