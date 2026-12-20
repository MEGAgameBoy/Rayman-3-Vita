A made-up "generated code" tree (written by hand, nothing from any game) in the
shape of tools/gekkorecomp's output. CI builds the game code file from it with
VitaSDK (`cmake -DR3V_GEN=tests/codefile --target r3v_code_file`) to check that
the toolchain's `gcc -r` output only needs what xl_imports.txt lists and only
uses relocation types runtime/src/gc/xl_module.c applies.
