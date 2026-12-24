# GCC's OpenMP runtime, which llama.cpp needs and a minimal server does not
# have, with its license beside it. Read by the two scripts that send it along:
# packaging/cli/package.sh and packaging/runtime/core.sh.

# carry_libgomp <the module that links it> <the folder it goes into>
# Copies it from this machine, and writes libgomp.txt. Fails when the module
# does not link it.
carry_libgomp() {
    local library text
    library="$(ldd "$1" | awk '/libgomp/ {print $3}')"
    [ -n "$library" ] || return 1
    cp -L "$library" "$2/" || return 1
    {
        cat <<'NOTICE'
libgomp.so.1 in this folder is the OpenMP runtime of GCC, https://gcc.gnu.org,
copied as it is from the machine this download was built on. It is copyright
Free Software Foundation, Inc., and licensed under the GNU General Public
License, version 3 or later, with the GCC Runtime Library Exception, version
3.1, which lets it go along with a program under another license.

Its source is part of GCC, https://ftp.gnu.org/gnu/gcc/, and of the package it
was copied from. A newer libgomp.so.1 can be put in its place.

NOTICE
        # What the package it is from says of it, and the license whole: where
        # Debian and Ubuntu keep them, and Arch.
        for text in /usr/share/doc/libgomp1/copyright /usr/share/licenses/libgomp/RUNTIME.LIBRARY.EXCEPTION \
            /usr/share/common-licenses/GPL-3 /usr/share/licenses/spdx/GPL-3.0-or-later.txt; do
            if [ -f "$text" ]; then
                printf '%s\n\n' "------------------------------------------------------------------------"
                cat "$text"
                printf '\n'
            fi
        done
    } > "$2/libgomp.txt"
}
