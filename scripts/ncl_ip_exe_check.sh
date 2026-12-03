#!/bin/bash
# ctest ip_exe_filter: under LD_PRELOAD with NCL_IP_EXE set, this shell (and the
# programs it starts besides the named one) must leave the library inactive; the
# named program prints the library's banner once.
"$@" 4 1000 8 1000
