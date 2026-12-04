lh_harness(main FLAGS -std=c99 -O2 -g -Wall -Wextra -Werror INCLUDES runtime RUNTIME_ALL
  SOURCES tests/frame_abc_harness.c LIBS -lm)
