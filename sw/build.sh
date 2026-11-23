#!/bin/sh
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/.." && pwd)
src="$root/src"
inc="$root/include"
lib="$root/lib"
obj="$root/build/sw"

case "$(uname -s)" in
    Darwin)
        shared="$lib/liblit.dylib"
        ;;
    *)
        shared="$lib/liblit.so"
        ;;
esac

mkdir -p "$lib" "$obj"
rm -f "$lib/liblit.a" "$shared"

for unit in lit lit_soc lit_ooo; do
    cc -std=c11 -Wall -Wextra -Werror -O2 -fPIC -I"$inc" \
       -c "$src/$unit.c" -o "$obj/$unit.o"
done

ar rcs "$lib/liblit.a" "$obj/lit.o" "$obj/lit_soc.o" "$obj/lit_ooo.o"
cc -shared "$obj/lit.o" "$obj/lit_soc.o" "$obj/lit_ooo.o" -o "$shared"

printf '%s\n' "$lib/liblit.a" "$shared"
