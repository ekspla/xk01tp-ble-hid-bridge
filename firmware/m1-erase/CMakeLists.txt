# Copyright (c) 2026 hirosato.sou
#
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(m1_erase)
target_sources(app PRIVATE src/main.c)
