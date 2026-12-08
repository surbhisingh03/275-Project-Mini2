#!/bin/bash
# even PEs run the C program, odd PEs run Python
if [ $((PGAS_PE % 2)) -eq 0 ]; then
    exec ./build/mixed
else
    exec python3 python/mixed.py
fi
