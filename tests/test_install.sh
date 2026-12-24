#!/usr/bin/env bash
# Tests for install.sh's pure logic: version comparison, the CUDA-vs-hardware
# table, and CMake version detection. Getting these wrong means a GPU that
# silently cannot be used, so they are worth pinning down.

set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CRUCIBLE_INSTALL_LIB=1
export CRUCIBLE_INSTALL_LIB
# shellcheck disable=SC1091
source "$HERE/../install.sh"

PASS=0
FAIL=0

check() {
    local what="$1"; shift
    if "$@"; then
        PASS=$((PASS + 1))
    else
        FAIL=$((FAIL + 1))
        printf '    FAIL: %s\n' "$what"
    fi
}

check_not() {
    local what="$1"; shift
    if "$@"; then
        FAIL=$((FAIL + 1))
        printf '    FAIL: %s (expected false)\n' "$what"
    else
        PASS=$((PASS + 1))
    fi
}

check_eq() {
    local what="$1" actual="$2" expected="$3"
    if [ "$actual" = "$expected" ]; then
        PASS=$((PASS + 1))
    else
        FAIL=$((FAIL + 1))
        printf '    FAIL: %s\n         got: %s\n    expected: %s\n' "$what" "$actual" "$expected"
    fi
}

echo "install.sh logic tests"
echo

echo "  cmake_version_ok"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
make_fake_cmake() {
    printf '#!/bin/sh\necho "cmake version %s"\n' "$1" > "$TMP/cmake"
    chmod +x "$TMP/cmake"
}
make_fake_cmake "3.28.3"; check     "3.28.3 accepted" cmake_version_ok "$TMP/cmake"
make_fake_cmake "3.24.0"; check     "3.24.0 accepted" cmake_version_ok "$TMP/cmake"
make_fake_cmake "3.22.1"; check_not "3.22.1 rejected" cmake_version_ok "$TMP/cmake"
make_fake_cmake "4.0.1";  check     "4.0.1 accepted"  cmake_version_ok "$TMP/cmake"
check_not "a missing cmake is rejected" cmake_version_ok "$TMP/definitely-not-here"

# --------------------------------------------------------------------------
# Package lists
#
# Two lists, and only two. A Vulkan SDK and a CUDA toolkit used to be installed
# here as well -- gigabytes of CUDA, on a machine that might never ask for a
# GPU runtime -- so that a runtime could be built later. The program installs
# what a runtime needs when you ask it for one, on the machine that will run
# it, so the installer has no business fetching a compiler for a compile that
# may never happen.
# --------------------------------------------------------------------------
echo
echo "  resolve_packages"

for manager in apt dnf pacman zypper brew; do
    PKG="$manager" resolve_packages
    check_not "$manager names no Vulkan SDK" \
              grep -qiE "vulkan|spirv|glslc|shaderc" <<< "${PKGS_BASE[*]:-} ${PKGS_GUI[*]:-}"
    check_not "$manager names no CUDA toolkit" \
              grep -qi "cuda" <<< "${PKGS_BASE[*]:-} ${PKGS_GUI[*]:-}"
done

PKG=apt resolve_packages
check     "apt base includes a compiler" \
          grep -q "build-essential" <<< "${PKGS_BASE[*]:-}"
check     "apt names the interface's headers" \
          grep -q "libwebkit2gtk-4.1-dev" <<< "${PKGS_GUI[*]:-}"

# resolve_packages ends in a `case`, and a stray non-zero exit there would
# abort the caller under `set -e`. This is the bug that once silently killed
# --check, so it is pinned.
PKG=apt resolve_packages
check_eq  "resolve_packages succeeds" "$?" "0"

# --------------------------------------------------------------------------
# The application-menu entry
#
# A GUI that is only on PATH is not installed as far as a desktop is concerned.
# --------------------------------------------------------------------------
echo
echo "  the desktop entry"

check     "a .desktop file is installed with the GUI" \
          grep -q 'crucible.desktop' "$HERE/../CMakeLists.txt"
check     "and an icon for it" \
          grep -q 'icons/hicolor/scalable/apps' "$HERE/../CMakeLists.txt"
# Both go in the same component, or `--install --component crucible` skips them
# and the uninstaller's manifest never mentions them.
check     "both are in the crucible component" \
          test "$(grep -c 'COMPONENT ${CRUCIBLE_INSTALL_COMPONENT}' "$HERE/../CMakeLists.txt")" -ge 5
# ~/.local/bin is on PATH for a login shell and very often not for a launcher,
# so a bare Exec=crucible is an icon that does nothing when clicked.
check     "Exec is an absolute path, not a bare name" \
          grep -q 'CMAKE_INSTALL_FULL_BINDIR' "$HERE/../CMakeLists.txt"
check     "the entry names the icon" \
          grep -q '^Icon=crucible$' "$HERE/../packaging/linux/crucible.desktop.in"
# Must match the class the window actually sets, or the dock shows the running
# window as a second, generic application.
check     "StartupWMClass matches the window class the app sets" \
          grep -q '^StartupWMClass=crucible$' "$HERE/../packaging/linux/crucible.desktop.in"
check     "and the app really sets that class" \
          grep -q 'crucible' "$HERE/../src/gui/window.cpp"
# Uninstall has to take them, or the menu keeps offering a Crucible that is gone.
check     "the uninstaller removes the desktop entry" \
          grep -q 'crucible.desktop' "$HERE/../src/app/uninstall.cpp"
check     "and install.sh sweeps it too" \
          grep -q 'share/applications/crucible.desktop' "$HERE/../install.sh"

# --------------------------------------------------------------------------
# pkg_available
#
# This is the check that decides whether the desktop app gets built, so getting
# it wrong costs the whole GUI silently.
#
# It used to be `apt-cache policy "$1" | grep -q ...`. grep -q exits at the
# first match, apt-cache gets a SIGPIPE, and under the `set -o pipefail` this
# script runs with, the pipeline reports 141. Every package on every apt system
# therefore looked unavailable, the desktop app was skipped with "no
# OpenGL/GLFW development packages here", and the install carried on as if that
# were a fact about the machine. These run under pipefail on purpose.
# --------------------------------------------------------------------------
echo
echo "  pkg_available"

if command -v apt-cache >/dev/null 2>&1; then
    set -o pipefail
    # A package that certainly exists wherever apt does. Not a GUI package:
    # this is about the mechanism, not about any one distribution's naming.
    PKG=apt
    check     "an installable package is reported available under pipefail" \
              pkg_available bash
    check_not "a package that does not exist is reported unavailable" \
              pkg_available crucible-no-such-package-exists
    # The failure mode was that *every* name came back false, so a check that
    # only ever asked about one name would have passed throughout.
    real_available=1
    for _p in bash coreutils grep sed; do
        pkg_available "$_p" || real_available=0
    done
    check_eq  "several installable packages in a row all report available" \
              "$real_available" "1"
    set +o pipefail
else
    echo "    (skipped: no apt-cache on this machine)"
fi

# --------------------------------------------------------------------------
# verify_gui_prerequisites
#
# Crucible is one program now and its window is the platform's webview, so
# this no longer chooses between a window and a terminal -- it either finds
# WebKitGTK's development files or stops with the command to install them.
# The old version stepped down to a terminal build on a machine with no
# OpenGL headers, which is how a GUI-less install used to happen silently.
# --------------------------------------------------------------------------
echo
echo "  verify_gui_prerequisites"

if [ "$(uname -s)" = "Darwin" ]; then
    # WKWebView is part of the system, so there is nothing to look for.
    check "macOS needs no webview package" verify_gui_prerequisites
else
    # `die` exits, so each case runs in a subshell and is judged by its status.
    #
    # The positional parameters are cleared before sourcing: install.sh parses
    # its own arguments even in library mode, and a shell's `$1` left in place
    # is read as a flag it does not have.
    in_subshell() {
        bash -c 'CRUCIBLE_INSTALL_LIB=1; export CRUCIBLE_INSTALL_LIB
                 script=$1; shift; fn=$1; set --
                 . "$script" >/dev/null 2>&1
                 "$fn"' _ "$HERE/../install.sh" "$@" >/dev/null 2>&1
    }

    if command -v pkg-config >/dev/null 2>&1 &&
       { pkg-config --exists webkit2gtk-4.1 || pkg-config --exists webkit2gtk-4.0; }; then
        check "a machine with WebKitGTK's headers passes the check" \
              in_subshell verify_gui_prerequisites
    else
        check_not "a machine without WebKitGTK's headers is stopped, not stepped down" \
                  in_subshell verify_gui_prerequisites
    fi

    # Without pkg-config there is nothing to ask, and refusing to install
    # because the lookup tool is missing would be the wrong answer.
    check "a missing pkg-config warns and carries on" \
          bash -c 'CRUCIBLE_INSTALL_LIB=1; export CRUCIBLE_INSTALL_LIB
                   script=$1; set --
                   . "$script" >/dev/null 2>&1
                   PATH=/nonexistent; verify_gui_prerequisites' _ "$HERE/../install.sh"
fi

# --------------------------------------------------------------------------
# Build directory
#
# Loadable runtimes are shared libraries, which need symlinks. A checkout on
# exFAT cannot hold them, so the build tree has to move.
# --------------------------------------------------------------------------
echo
echo "  choose_build_dir"

SRC_DIR="$TMP/checkout"
mkdir -p "$SRC_DIR"
choose_build_dir
check_eq  "the build tree sits beside the source" "$BUILD_DIR" "$SRC_DIR/build"

# --------------------------------------------------------------------------
# Symlink-free shared libraries
#
# llama.cpp writes libggml-base.so.0.9.4 with libggml-base.so as a symlink
# beside it, and neither exFAT nor NTFS can hold a symlink -- so a checkout on
# an external drive shared with Windows could not be built in. The installer
# used to detect that and move the build tree into the cache directory. It no
# longer has to, because Crucible strips the version suffixes and the libraries
# come out as plain files; these pin that the detection stays gone and the
# stripping stays wired up, in both places that compile llama.cpp.
# --------------------------------------------------------------------------
# Re-running the installer over an old build tree is now the ordinary case,
# not a rare one: the build stays in the checkout instead of being relocated to
# a fresh cache directory. A CMakeCache remembering paths this tree no longer
# has -- a moved home, a restored backup, a source directory pointed elsewhere
# once -- makes cmake refuse to reuse it, and the cache is pure derived data,
# so the installer clears it and tries once more rather than dying on a log.
check     "a stale build cache is cleared and retried, not fatal" \
          grep -q "the existing build directory is stale" "$HERE/../install.sh"
check     "and the retry runs the same configure as the first attempt" \
          test "$(grep -c 'run_configure' "$HERE/../install.sh")" -ge 3

check_not "the installer no longer probes for symlink support" \
          grep -q "symlink-probe" "$HERE/../install.sh"
check_not "and never relocates the build tree" \
          grep -q "no symlinks; building in" "$HERE/../install.sh"
check     "the unversioning helper exists" \
          test -f "$HERE/../cmake/CrucibleUnversion.cmake"
check     "the dependency setup includes it" \
          grep -q "CrucibleUnversion.cmake" "$HERE/../cmake/CrucibleDependencies.cmake"
check     "and sweeps llama.cpp's targets once they exist" \
          grep -q 'crucible_unversion_directory("\${llama_SOURCE_DIR}")' \
               "$HERE/../cmake/CrucibleDependencies.cmake"
check_not "configuring without symlinks is no longer a fatal error" \
          grep -q "CRUCIBLE_FS_HAS_SYMLINKS" "$HERE/../cmake/CrucibleDependencies.cmake"
# The in-app runtime builder runs cmake on llama.cpp directly, with no Crucible
# CMakeLists in the picture, so it has to inject the same thing itself.
check     "the runtime builder injects the same hook" \
          grep -q "CMAKE_PROJECT_INCLUDE" "$HERE/../src/runtime/builder.cpp"
check     "and defines the sweep it points at" \
          grep -q "crucible_unversion_directory" "$HERE/../src/runtime/builder.cpp"

echo
echo "  llama tag"
# A runtime built from a different llama.cpp tag would load and then crash on
# the first tensor. The installer used to carry a copy of the tag so it could
# seed a llama.cpp checkout for the in-app runtime builder; it asks the program
# for runtimes now, so there is one place the tag is written down and one
# place it is read.
check_not "the installer does not carry a copy of the llama tag" \
          grep -q "LLAMA_TAG" "$HERE/../install.sh"
check     "CMake pins it" \
          grep -qE 'CRUCIBLE_LLAMA_TAG b[0-9]+' "$HERE/../cmake/CrucibleDependencies.cmake"

# The same tag is compiled into the binary for the in-app runtime builder.
check     "CMakeLists passes the tag to the compiler" \
          grep -q 'CRUCIBLE_LLAMA_TAG="\${CRUCIBLE_LLAMA_TAG}"' "$HERE/../CMakeLists.txt"

# --------------------------------------------------------------------------
# Overall progress
#
# The five parts are nowhere near equal in length, so the main bar weights
# them. A bar that moved a fifth per part would read 80% with the entire build
# still ahead of it, which is worse than showing nothing.
# --------------------------------------------------------------------------
echo
echo "  overall_percent"

WEIGHT_SUM=0
for ((_w = 1; _w <= STEP_TOTAL; _w++)); do WEIGHT_SUM=$((WEIGHT_SUM + STEP_WEIGHTS[_w])); done
check_eq  "weights cover exactly the whole install" "$WEIGHT_SUM" "100"
check_eq  "one weight per part, plus the unused zeroth" \
          "${#STEP_WEIGHTS[@]}" "$((STEP_TOTAL + 1))"

# The overall figure is the weighted sum of the finished parts plus however
# far STEP_PCT says the current one has got.
BEFORE_5=$(( ${STEP_WEIGHTS[1]} + ${STEP_WEIGHTS[2]} + ${STEP_WEIGHTS[3]} + ${STEP_WEIGHTS[4]} ))

STEP_PCT=0
STEP_NUM=0; check_eq "nothing done before the first part" "$(overall_percent)" "0"
STEP_NUM=1; check_eq "entering part 1"                    "$(overall_percent)" "0"
STEP_NUM=2; check_eq "entering part 2"                    "$(overall_percent)" "${STEP_WEIGHTS[1]}"
STEP_NUM=5; check_eq "entering part 5"                    "$(overall_percent)" "$BEFORE_5"
STEP_PCT=50
check_eq  "part 5 half done" "$(overall_percent)" "$((BEFORE_5 + STEP_WEIGHTS[5] / 2))"
STEP_NUM="$STEP_TOTAL"; STEP_PCT=100
check_eq  "the last part complete" "$(overall_percent)" "100"

# The build is the part worth weighting for: it must not read as nearly done.
STEP_NUM=5; STEP_PCT=0
check     "the main bar is under half way when the build starts" \
          test "$(overall_percent)" -lt 50

# Past the last part -- what the closing 100% bar sets.
STEP_NUM=$((STEP_TOTAL + 1)); STEP_PCT=0
check_eq  "past the end stays at 100"                     "$(overall_percent)" "100"

# Monotonic: the figure must never go backwards as a part progresses.
STEP_NUM=4
PREV=-1
MONOTONIC=1
for f in 0 10 25 50 75 90 100; do
    STEP_PCT="$f"
    CUR="$(overall_percent)"
    [ "$CUR" -lt "$PREV" ] && MONOTONIC=0
    PREV="$CUR"
done
check_eq  "progress within a part never goes backwards" "$MONOTONIC" "1"
STEP_NUM=0; STEP_PCT=0

# --------------------------------------------------------------------------
# Phases
#
# Each part is divided into phases that own a slice of it, so the per-part bar
# moves through the whole 0-100 whatever the part is doing. The two bars are
# the point of the display: one for the part, one for the install.
# --------------------------------------------------------------------------
echo
echo "  phases"

IS_TTY=0
STEP_NUM=2; STEP_PCT=0

# block_draw reports to stdout when there is no terminal, which is the right
# thing during a real install and only noise here.
phase 40 "first" >/dev/null
check_eq  "a phase starts where the part had got to"  "$STEP_PCT" "0"
phase_at 50 >/dev/null
check_eq  "half of a 40%-wide phase is 20% of the part" "$STEP_PCT" "20"
phase_at 100 >/dev/null
check_eq  "a full phase reaches its own end"           "$STEP_PCT" "40"
phase_end >/dev/null
check_eq  "ending a phase lands on its end exactly"    "$STEP_PCT" "40"

phase 60 "second" >/dev/null
check_eq  "the next phase starts where the last ended" "$PHASE_BASE" "40"
phase_at 50 >/dev/null
check_eq  "and is measured from there"                 "$STEP_PCT" "70"
phase_end >/dev/null
check_eq  "the phases of a part add up to all of it"   "$STEP_PCT" "100"

# cmake restarts its percentage for every target it builds, so a naive
# mapping would send the bar backwards several times during one compile.
STEP_PCT=0
phase 100 "third" >/dev/null
phase_at 90 >/dev/null
phase_at 10 >/dev/null
check_eq  "the bar never retreats"                     "$STEP_PCT" "90"

# A part whose phases add up to more than itself must still stop at 100.
STEP_PCT=0
phase 200 "overrun" >/dev/null
phase_at 100 >/dev/null
check_eq  "a part never reports more than complete"    "$STEP_PCT" "100"

STEP_NUM=0; STEP_PCT=0; PHASE_BASE=0; PHASE_SPAN=0

# --------------------------------------------------------------------------
# Install component
#
# llama.cpp and ggml install themselves into <prefix>/lib unconditionally,
# which for a system-wide install means a libllama.so that can shadow someone
# else's -- and files crucible --uninstall would leave behind. Installing only
# Crucible's own component is what stops that, so the flag is pinned here.
# --------------------------------------------------------------------------
echo
echo "  install component"

check     "CMakeLists puts Crucible's install rules in a component" \
          grep -q "COMPONENT \${CRUCIBLE_INSTALL_COMPONENT}" "$HERE/../CMakeLists.txt"
# Counting install(TARGETS) against COMPONENT used to stand in for this, and
# it is what let the bug through: the counts matched while the component was
# attached to the wrong artifact kind. What has to hold is that *every*
# artifact group in a rule names a component of its own, because options after
# LIBRARY or RUNTIME bind to that kind alone.
every_artifact_group_names_a_component() {
    awk '
        /install\(TARGETS/ { inrule = 1; group = 0; has = 0 }
        inrule {
            if ($0 ~ /(ARCHIVE|LIBRARY|RUNTIME|OBJECTS|FRAMEWORK|BUNDLE)[ \t]+DESTINATION/) {
                if (group && !has) bad = 1
                group = 1; has = 0
            }
            if ($0 ~ /COMPONENT/) has = 1
            if ($0 ~ /\)[ \t]*$/) {
                if (group && !has) bad = 1
                inrule = 0
            }
        }
        END { exit bad ? 1 : 0 }
    ' "$1"
}
check     "every artifact group in an install rule names its component" \
          every_artifact_group_names_a_component "$HERE/../CMakeLists.txt"
check     "the installer asks for that component" \
          grep -q -- "--install .* --component crucible" "$HERE/../install.sh"
check_eq  "every install invocation is scoped" \
          "$(grep -c 'CMAKE" --install' "$HERE/../install.sh")" \
          "$(grep -c -- '--install .* --component crucible' "$HERE/../install.sh")"
# GGML_BACKEND_DIR would bake an absolute search path into the binary and put
# the runtimes outside the component; the path is passed at startup instead.
check_not "GGML_BACKEND_DIR is not set" \
          grep -q "^ *set(GGML_BACKEND_DIR" "$HERE/../cmake/CrucibleDependencies.cmake"
# llama.cpp's libraries are installed for their binaries alone. mtmd carries
# a private header list too, and a rule with nowhere to put it warned at
# every configure.
check     "llama.cpp's header lists, public and private, are not installed" \
          grep -qF 'PROPERTIES PUBLIC_HEADER "" PRIVATE_HEADER ""' "$HERE/../CMakeLists.txt"

echo
echo "  the bar stays on one row"

# A bar that wraps can never be erased. The redraw moves the cursor up exactly
# one row, so a line that took two leaves the older bar stranded -- and a
# display whose whole point is that there is one of it printed a fresh dead bar
# at every phase, three of them on an ordinary 80-column terminal.
#
# Two things caused it, and both are pinned below. The elapsed clock was not
# counted in the room reserved for the label; and term_cols asked `tput cols`,
# which measures stdout -- and this is called from inside `$( )`, where stdout
# is a pipe, so tput fell back to terminfo's 80 whatever the window was really
# doing. Every window narrower than 80 wrapped every bar.
#
# Measured rather than read: the line is drawn and its columns counted.
bar_line_width() {   # columns, label, seconds on the clock
    ( IS_TTY=1; PROGRESS_ON=1; BLOCK_SHOWN=0; TERM_COLS="$1"
      PHASE_LABEL="$2"; PHASE_START=0; SECONDS="$3"
      STEP_NUM=5; STEP_PCT=50
      block_draw \
        | sed 's/\x1b\[[0-9;?]*[a-zA-Z]//g' | tr -d '\n' | wc -m | tr -d ' ' )
}

# Longer than any terminal here, so fit_label is doing real work, and a clock
# wide enough that forgetting it cannot be hidden by rounding.
BAR_LABEL="fetching https://github.com/mattsaund/Crucible.git into the cache"
for _cols in 30 40 50 60 72 80 100 132; do
    _drawn="$(bar_line_width "$_cols" "$BAR_LABEL" 100000)"
    check "at $_cols columns the bar fits, clock and all ($_drawn)" \
          test "$_drawn" -lt "$_cols"
done
# A short label must not be padded out to the edge either -- a phase with no
# clock yet is the common case and it has to leave the row alone as well.
check "a short label draws a short line" \
      test "$(bar_line_width 80 "configuring" 0)" -lt 80

check     "the room left for the label has the clock taken out of it" \
          grep -qF -- 'fit_label "$PHASE_LABEL" $(( room - ${#clock} ))' "$HERE/../install.sh"
check     "and on a row too tight for both, the clock is what goes" \
          grep -qF -- 'if [ "$room" -lt $(( ${#clock} + 4 )) ]; then' "$HERE/../install.sh"
check     "the width comes from the terminal, not from stdout" \
          grep -qF -- 'stty size </dev/tty' "$HERE/../install.sh"

echo
echo "  bars"
IS_TTY=0
check     "a bar renders its percentage" \
          grep -q "100%" <<< "$(draw_bar 100 "")"
check     "an out-of-range percentage is clamped, not drawn off the end" \
          grep -q "100%" <<< "$(draw_bar 140 "")"
check     "a negative percentage clamps to zero" \
          grep -q "0%" <<< "$(draw_bar -20 "")"

# One bar, for the whole install. There used to be a second bar underneath for
# the part running now; it is gone, and these pin that it stays gone -- two
# progress figures on screen at once is two numbers to reconcile, and the part
# being worked on is already named twice (in the ==> heading and in the label
# beside the bar).
IS_TTY=1
PROGRESS_ON=1
STEP_NUM=3; STEP_PCT=50; PHASE_LABEL="probe"; PHASE_START=0
BLOCK="$(block_draw)"
check     "the bar names the whole install"   grep -q "install" <<< "$BLOCK"
check     "the bar shows the phase label"     grep -q "probe"   <<< "$BLOCK"
check_eq  "the bar is exactly one row"        "$(printf '%s' "$BLOCK" | grep -c '')" "1"
check_not "the bar carries no second percentage" \
          grep -q "%.*%" <<< "$BLOCK"
check_not "the step counter is left to the heading above" \
          grep -q "\[3/5\]" <<< "$BLOCK"

# The elapsed clock. A phase that starts in the very first second has
# PHASE_START=0, and zero is a real start time -- it must not be mistaken for
# the -1 that means "no phase is running".
#
# What is asserted is that a clock appears at all, not what it reads. The
# elapsed figure is SECONDS - PHASE_START, and with PHASE_START=0 that is
# however long this script has been running: pinning it to "(0s)" made the
# check pass or fail on whether the machine was busy enough for the suite to
# take a second to get here.
STEP_NUM=3; STEP_PCT=0; PHASE_LABEL="prompt"
PHASE_START=0
check     "a phase that started in the first second still shows its clock" \
          grep -q "s)" <<< "$(block_draw)"
PHASE_START=-1
check_not "a part with no phase running shows no clock" \
          grep -q "s)" <<< "$(block_draw)"

# The bar goes up before the first part rather than with it, so it is on screen
# from the start of the install instead of appearing a few seconds in.
PROGRESS_ON=1; STEP_NUM=0; STEP_PCT=0; PHASE_LABEL="starting"
check     "the bar is drawn before the first part begins" \
          grep -q "install" <<< "$(block_draw)"

# ...but only once an install is actually under way, which is what keeps it out
# of --check, the banner and the uninstaller. All of those print through note(),
# which draws the block after every line.
PROGRESS_ON=0
check_eq  "nothing is drawn when no install is running" "$(block_draw)" ""

# Retiring it leaves one finished bar in the scrollback and stops the redraws,
# so the closing summary -- which is written with plain printf and knows nothing
# about the cursor arithmetic -- cannot land inside the block.
PROGRESS_ON=1; STEP_NUM=2; STEP_PCT=10; BLOCK_SHOWN=0
# Redirected rather than captured with $(...): a command substitution runs in a
# subshell, so the PROGRESS_ON=0 that retirement depends on would be discarded
# along with it and the test would be checking nothing.
progress_end > "$TMP/retired"
check     "retiring the bar leaves it at 100%" grep -q "100%" "$TMP/retired"
check_eq  "and stops it redrawing"             "$PROGRESS_ON" "0"
check_eq  "and nothing is drawn afterwards"    "$(block_draw)" ""

IS_TTY=0
PROGRESS_ON=0
STEP_NUM=0; STEP_PCT=0

# --------------------------------------------------------------------------
# The application
#
# Crucible's build carries no compute backend at all -- not even CPU. The
# runtimes are modules it loads, which the installer asks the program to fetch
# and Settings can add or take away, which is what makes the choice of backend
# reversible.
# --------------------------------------------------------------------------
echo
echo "  the install makes an application"

# One program, and it is the window. The terminal face it shared an engine with
# is gone, so there is nothing left to choose between -- but a script that still
# passes --no-gui should be told so rather than stopped by an unknown option.
check     "the old face switches are accepted and ignored" \
          grep -q -- '--gui|--no-gui) GUI_FLAG_SEEN=1' "$HERE/../install.sh"
check_not "and there is no build flag left to pass to cmake" \
          grep -q 'DCRUCIBLE_BUILD_GUI=' "$HERE/../install.sh"
check_not "nor an option in CMake to gate it" \
          grep -q 'CRUCIBLE_BUILD_GUI' "$HERE/../CMakeLists.txt"

check     "the window's packages are always installed" \
          grep -q 'if \[ "${#PKGS_GUI\[@\]}" -gt 0 \]; then' "$HERE/../install.sh"
# With no terminal build to step down to, a missing header is a stop with an
# instruction rather than a quieter install nobody asked for.
check     "a missing window library stops with an instruction" \
          grep -q 'are needed to build Crucible' "$HERE/../install.sh"
check_not "and never quietly builds something else instead" \
          grep -q 'building the terminal program only' "$HERE/../install.sh"

# The desktop app was being dropped whenever any one of its seven package names
# was not installable, so a single renamed or retired package cost the whole
# GUI. The set is filtered to what the release carries and the decision is made
# from the headers instead.
check     "one unavailable package no longer cancels the desktop app" \
          grep -q 'gui_have+=(' "$HERE/../install.sh"
# Asked of pkg-config, because that is how CMake looks for WebKitGTK and the
# two have to agree -- a check that passed where the build then failed would
# be worse than no check at all.
check     "the decision is made by asking pkg-config, as CMake does" \
          grep -q 'pkg-config --exists webkit2gtk-4.1' "$HERE/../install.sh"
check     "and the older 4.0 series counts too" \
          grep -q 'pkg-config --exists webkit2gtk-4.0' "$HERE/../install.sh"
check     "the header check runs even under --no-deps" \
          grep -q '^    verify_gui_prerequisites$' "$HERE/../install.sh"
# The summary reports what is on the disk rather than what was asked for.
check     "the install verifies the binary actually landed" \
          grep -qF '[ ! -x "$PREFIX/bin/crucible" ]' "$HERE/../install.sh"

# An application, not just a command: a bundle on macOS, a menu entry on Linux,
# shortcuts on Windows. This is the part somebody clicks.
check     "macOS gets an application bundle" \
          grep -qF 'app="$APP_BUNDLE_DIR/Crucible.app"' "$HERE/../install.sh"
check     "in /Applications when that is writable, and the home one when not" \
          grep -qF '[ -w /Applications ] && APP_BUNDLE_DIR="/Applications"' "$HERE/../install.sh"
check     "the bundle launches the installed binary rather than copying it" \
          grep -q 'exec "$PREFIX/bin/crucible"' "$HERE/../install.sh"
check     "and it carries the icon, made the way the disk image's is" \
          grep -q 'packaging/macos/icns.sh' "$HERE/../install.sh"
check     "Windows gets a Start Menu and Desktop shortcut" \
          grep -q "GetFolderPath('Programs')" "$HERE/../install.ps1"
check     "with the icon copied out of the checkout, which may be deleted" \
          grep -q 'crucible.ico' "$HERE/../install.ps1"
check     "and the uninstall takes the shortcuts with it" \
          grep -q "Remove-Item (Join-Path \$where 'Crucible.lnk')" "$HERE/../install.ps1"
# The icons themselves are in the repository, because neither sips nor the
# shortcut can rasterize an SVG.
check     "the bitmap icons are shipped" \
          test -f "$HERE/../packaging/icons/crucible.png"
check     "including the Windows one" \
          test -f "$HERE/../packaging/icons/crucible.ico"
# The Mac's is drawn to Apple's grid rather than generated, and both roads to
# a Mac application use it.
check     "and the Mac's own" \
          test -s "$HERE/../packaging/icons/crucible-mac.png"
check     "which the disk image's application is given" \
          grep -q 'crucible-mac.png' "$HERE/../packaging/macos/dmg.sh"
check     "and so is the one a source install makes" \
          grep -q 'crucible-mac.png' "$HERE/../install.sh"
# Made, not only asked for: sips alone could not write an .icns from it, and a
# check that read the installer's text passed while every install had no icon.
if [ "$(uname -s)" = "Darwin" ]; then
    ICNS_OUT="$(mktemp -d)/crucible.icns"
    check "the Mac icon really becomes an .icns" \
          sh "$HERE/../packaging/macos/icns.sh" "$HERE/../packaging/icons/crucible-mac.png" "$ICNS_OUT"
    check "with the sizes the dock asks for" \
          sh -c "iconutil -c iconset '$ICNS_OUT' -o '$ICNS_OUT.iconset' && test -s '$ICNS_OUT.iconset/icon_512x512@2x.png'"
fi

# Windows keeps the switches too, and ignores them the same way.
check     "Windows still takes -NoGui without failing" \
          grep -q '\[switch\] \$NoGui' "$HERE/../install.ps1"
check_not "and passes no build flag for it" \
          grep -q 'CRUCIBLE_BUILD_GUI' "$HERE/../install.ps1"

echo
echo "  no runtimes are installed"

check_not "the installer builds no runtime" \
          grep -q "prebuild_runtime" "$HERE/../install.sh"
check_not "no backend modules are installed by CMake" \
          grep -q "GGML_AVAILABLE_BACKENDS" "$HERE/../CMakeLists.txt"
check     "the CPU backend is not compiled into the build" \
          grep -q "set(GGML_CPU              OFF CACHE INTERNAL" \
          "$HERE/../cmake/CrucibleDependencies.cmake"
# ggml sets GGML_METAL_DEFAULT and GGML_BLAS_DEFAULT to ON under APPLE, so
# "no backend at all" is only true on a Mac if all three are named explicitly.
for opt in GGML_METAL GGML_BLAS GGML_ACCELERATE; do
    check "the base build turns $opt off (ggml defaults it on for Apple)" \
          grep -q "set($opt *OFF CACHE INTERNAL" \
          "$HERE/../cmake/CrucibleDependencies.cmake"
done

# Same defaults, same problem, one layer down: a CPU runtime built on a Mac
# would otherwise emit ggml-metal and ggml-blas alongside it.
# The interface has no typeface of its own: the system's, or the one the Font
# setting names. Math is KaTeX, compiled in, and a KaTeX that will not fetch
# must leave math as its TeX rather than fail the build.
check_not "no interface font is compiled in" \
          grep -q 'CRUCIBLE_FONT_TAG\|JetBrains' "$HERE/../cmake/CrucibleDependencies.cmake"
check     "KaTeX is fetched and pinned" \
          grep -q 'URL_HASH SHA256=966d9c85' "$HERE/../cmake/CrucibleDependencies.cmake"
check     "a KaTeX that will not embed does not break the build" \
          grep -q 'math will show as its TeX source' \
          "$HERE/../cmake/CrucibleDependencies.cmake"
check     "the window knows whether it has KaTeX" \
          grep -q 'CRUCIBLE_HAS_KATEX' "$HERE/../src/gui/window.cpp"

echo
echo "  Windows"

# The Windows installer is a separate script, because PowerShell is what is
# there and bash is not. It has to offer the same shape of thing.
check     "there is a Windows installer" \
          test -f "$HERE/../install.ps1"
check     "it takes the same options the shell one does" \
          grep -q 'param(' "$HERE/../install.ps1"
for opt in Prefix Gui Uninstall Check; do
    check "  -$opt" grep -q "\\\$$opt" "$HERE/../install.ps1"
done
check_not "and no longer takes a GPU SDK to install" \
          grep -q -- '-Gpu\|\$Gpu' "$HERE/../install.ps1"
# It must not build a runtime either: that decision is the same on every
# platform, and it belongs to the settings screen.
check_not "it does not build a GPU runtime" \
          grep -q 'CRUCIBLE_BUILD_RUNTIME\|prebuild_runtime' "$HERE/../install.ps1"
check     "it installs only Crucible's own component" \
          grep -q -- "'--component', 'crucible'" "$HERE/../install.ps1"

# Run as `irm | iex`, or as the scriptblock the uninstall line builds, there is
# no script file -- and there `exit` ends PowerShell, not the script. Every
# failure closed the window and took its message with it.
check_not "Windows never ends with a bare exit" \
          grep -qE '^[[:space:]]*exit [0-9]|[;{][[:space:]]*exit [0-9]' "$HERE/../install.ps1"
check     "and exits only when it was run from a file" \
          grep -q 'if (\$FromFile) { exit \$State.ExitCode }' "$HERE/../install.ps1"
# winget installs the Build Tools with no workload unless told, which is
# MSBuild and nothing to compile with.
check     "the Build Tools come with the C++ workload" \
          grep -q 'Microsoft.VisualStudio.Workload.VCTools' "$HERE/../install.ps1"
# Windows PowerShell 5.1 turns a native program's redirected stderr into
# errors, and under ErrorActionPreference Stop the first one ends the script.
check     "native programs run with their stderr not fatal" \
          grep -q "function Invoke-Native" "$HERE/../install.ps1"
# RPATH is an ELF idea. On Windows the loader looks beside the executable, so
# the libraries have to be installed there instead.
check     "Windows installs the libraries beside the binary" \
          grep -q 'RUNTIME DESTINATION \${CMAKE_INSTALL_BINDIR}' "$HERE/../CMakeLists.txt"
check     "and does not try to bake in an RPATH" \
          grep -q 'CRUCIBLE_BACKEND_DL AND NOT WIN32' "$HERE/../CMakeLists.txt"
# And macOS spells "the directory this binary is in" as @loader_path. It reads
# $ORIGIN as the name of a directory that does not exist, so an installed
# crucible could not find libllama.dylib and would not start.
check     "macOS bakes in @loader_path rather than \$ORIGIN" \
          grep -q 'set(CRUCIBLE_ORIGIN "@loader_path")' "$HERE/../CMakeLists.txt"
# MSVC assumes the system code page without this and mangles every non-ASCII
# glyph the sprite and the expert panel draw with.
check     "MSVC is told the sources are UTF-8" \
          grep -q 'COMPILE_LANGUAGE:C,CXX>:/utf-8' "$HERE/../CMakeLists.txt"
# And told to report the standard it is compiling. Without /Zc:__cplusplus it
# says C++98 whatever it is doing, and llama.cpp picks a string type by that.
check     "MSVC reports the real __cplusplus" \
          grep -q 'COMPILE_LANGUAGE:CXX>:/Zc:__cplusplus' "$HERE/../CMakeLists.txt"
# add_compile_options reaches only targets created after it, so flags meant for
# llama.cpp have to come before the step that creates it. They sat below every
# target once, and applied to none.
msvc_line="$(grep -n 'COMPILE_LANGUAGE:CXX>:/Zc:__cplusplus' "$HERE/../CMakeLists.txt" | head -1 | cut -d: -f1)"
deps_line="$(grep -n '^include(cmake/CrucibleDependencies.cmake)' "$HERE/../CMakeLists.txt" | cut -d: -f1)"
core_line="$(grep -n '^add_library(crucible_core' "$HERE/../CMakeLists.txt" | cut -d: -f1)"
defs_line="$(grep -n 'add_compile_definitions(NOMINMAX' "$HERE/../CMakeLists.txt" | head -1 | cut -d: -f1)"
check     "and says so before the dependencies are created" \
          [ "${msvc_line:-999999}" -lt "${deps_line:-0}" ]
check     "and defines NOMINMAX before Crucible's own targets exist" \
          [ "${defs_line:-999999}" -lt "${core_line:-0}" ]

echo
echo "  the built-in fallback seat is gone"

# It was a tenth expert the delegator could never name. Any ordinary seat can
# play that part now, and routing.default_expert says which.
check_not "no expert is special-cased as a fallback" \
          grep -rq 'kFallbackId' "$HERE/../src" "$HERE/../include"
check_not "no seat is marked unroutable" \
          grep -rq 'routable' "$HERE/../src" "$HERE/../include"
check     "the nominated default is what catches the rest" \
          grep -q 'default_expert' "$HERE/../include/crucible/config/config.hpp"

echo
echo "  Crucible brings its own Python"

check     "the installer fetches it, --no-trainer or not" \
          grep -q '^    install_python$' "$HERE/../install.sh"
check     "and asks the system for none" \
          bash -c '! grep -q "PKGS_PY=(" "$1"' _ "$HERE/../install.sh"
check     "the Windows installer fetches it too" \
          grep -q -- '--install-python' "$HERE/../install.ps1"
check     "the program can fetch it by itself" \
          grep -q '"--install-python"' "$HERE/../src/app/cli.cpp"

echo
echo "  a prompt can change hands"

# The verb table specifically, not the instructions -- those name it too, so a
# grep for the word alone would pass with the verb renamed out from under it.
check     "HANDOFF is in the verb table" \
          grep -qE '"HANDOFF", +ToolKind::Handoff' "$HERE/../src/tools/workshop.cpp"
# The loop is the orchestrator's, in Python, and a handoff goes through the
# same route() a prompt does.
check     "the loop re-routes on one" \
          grep -q 'taken = self.hand_off(' \
          "$HERE/../scripts/orchestrator/crucible_orchestrator/chat.py"
check     "and the delegator decides it, the same way it decides a prompt" \
          grep -q 'decision = routing.route(self.core, {' \
          "$HERE/../scripts/orchestrator/crucible_orchestrator/chat.py"
# The memory argument for the design: an expert is resident while something
# holds it, and after that only until a load needs its room. A turn holds its
# expert's model through the one door every seat does, and that door is
# where the lease and the swap are.
check     "a turn takes its seat through the door every seat does" \
          grep -q 'chat->held = hold_model(' "$HERE/../src/engine/engine_chat.cpp"
check     "an expert is freed for the next when the next needs its room" \
          grep -q 'acquire_expert' "$HERE/../src/engine/engine.cpp"
# There is no other mode to work in: a message is worked in one loop, not
# decided into an answer or a build.
check_not "nothing decides a message into a build" \
          test -e "$HERE/../scripts/orchestrator/crucible_orchestrator/intent.py"
check_not "and there is no build loop beside the chat's" \
          test -e "$HERE/../scripts/orchestrator/crucible_orchestrator/build.py"

echo
echo "  no runtimes are installed (continued)"

check     "a runtime build turns off BLAS and Accelerate" \
          grep -q -- '-DGGML_BLAS=OFF' "$HERE/../src/runtime/builder.cpp"
check     "a runtime build turns off Metal unless Metal is what was asked for" \
          grep -q "kind != BackendKind::Metal" "$HERE/../src/runtime/builder.cpp"

# The installer used to copy the llama.cpp checkout the build had already
# fetched into the data directory, so that building a runtime later needed no
# network. It left several hundred megabytes on disk for a compile that might
# never be asked for. The program fetches its own source when a runtime has to
# be compiled, and a prebuilt one needs none.
check_not "the installer seeds no llama.cpp checkout" \
          grep -q "seed_runtime_source\|runtime-src" "$HERE/../install.sh"
check_not "and its summary no longer reports a runtime that was never installed" \
          grep -q "runtimes :" "$HERE/../install.sh"
check_not "nor a \"next steps\" list telling you to go and build one" \
          grep -q "open .*Runtimes.*Pick CPU" "$HERE/../install.sh"

echo "  failure reporting"

# The report Matt got from the Mac was 25 lines of successful status messages
# and no error, because the tail of a log is not where the error necessarily
# is. A failure report that omits the failure costs a whole round trip.
buried_log="$(mktemp)"; buried_out="$(mktemp)"
{
    echo "CMake Error at ggml/src/CMakeLists.txt:592 (add_subdirectory):"
    echo "  The source directory does not contain a CMakeLists.txt file."
    i=1
    while [ "$i" -le 30 ]; do echo "-- harmless status line $i"; i=$((i + 1)); done
} > "$buried_log"
show_log_tail "$buried_log" 25 > "$buried_out" 2>&1 || true

check     "an error buried above the tail is still reported" \
          grep -q "CMake Error" "$buried_out"
check     "the tail is shown as well, not instead" \
          grep -q "harmless status line 30" "$buried_out"
rm -f "$buried_log" "$buried_out"

echo "  bash 3.2 on macOS"

# macOS ships bash 3.2.57 and always will -- Apple froze it in 2007 over the
# GPLv3 -- so `#!/usr/bin/env bash` finds 3.2 on a machine that has not
# installed a newer one, which is every machine this script is run on.
#
# 3.2 scans a bare $name with isalnum() a byte at a time, and macOS's ctype
# table answers yes for the bytes of a UTF-8 character. So a bare color
# variable written against a tick becomes a variable whose name has the tick's
# three bytes glued on the end, which is unset, and `set -u` kills the install --
# which is exactly what happened at step 2/5, reported as
# "C_GRN?: unbound variable" because the terminal cannot print the bytes back.
#
# Linux never shows this: glibc's isalnum says no for those bytes, so the same
# line is correct here and fatal there. Braces are the fix, and this is the
# check that keeps them.
# grep -P is GNU-only, and this check has to run on the machine it is about.
# LC_ALL=C makes the bracket a byte range rather than a character one, which is
# the whole point: it is the raw bytes 3.2 misreads.
check_not "no bare \$VAR is followed by a non-ASCII character (bash 3.2 eats it)" \
          env LC_ALL=C grep -qE '[$][A-Za-z_][A-Za-z0-9_]*[^ -~'"$(printf '\t')"']' \
          "$HERE/../install.sh" "$HERE/../tests/test_install.sh" \
          "$HERE/../tests/test_uninstall.sh"

# The 4.x features that would fail the same way: silently on Linux, fatally on
# a Mac. Associative arrays and the upper/lower-casing expansions are the ones
# most likely to be reached for here.
check_not "no bash 4+ syntax the Mac's shell cannot parse" \
          grep -qE '(declare|local) -[A]|(declare|local) -[n]|map[f]ile|read[a]rray|[$][{][A-Za-z_][A-Za-z0-9_]*(\^\^|,,)' \
          "$HERE/../install.sh" "$HERE/../tests/test_install.sh" \
          "$HERE/../tests/test_uninstall.sh"

# An empty array expanded as "${arr[@]}" is an unbound variable in 3.2 -- so
# the Mac, where PKGS_GUI is empty, is the one machine where it fires.
# ${arr[@]+"${arr[@]}"} is the portable spelling.
check_not "no bare \"\${arr[@]}\" expansion (empty arrays are fatal in bash 3.2)" \
          grep -qE '[^+]"[$][{]PKGS_[A-Z]*\[@\][}]"' "$HERE/../install.sh"

echo
echo "  the crucible component carries the libraries the binary links against"

# The bug this pins down: in install(TARGETS), every option after LIBRARY or
# RUNTIME binds to that artifact kind alone. A single trailing COMPONENT
# attaches to RUNTIME and leaves the LIBRARY rule in CMake's default
# "Unspecified" component, which `--install --component crucible` never
# installs. The binaries land, the shared objects they need do not, and
# crucible dies on startup with
#   "libllama.so: cannot open shared object file: No such file or directory".
#
# Read off the generated install script rather than by installing: it names the
# component of every file, needs no build, and is what CMake will actually run.
filed_under_crucible() {
    awk -v want="$2" '
        /^if\(CMAKE_INSTALL_COMPONENT STREQUAL "/ {
            component = $0
            sub(/.*STREQUAL "/, "", component)
            sub(/".*/, "", component)
        }
        index($0, want) { if (component == "crucible") seen = 1; else if (component != "cli") wrong = 1 }
        END { exit (seen && !wrong) ? 0 : 1 }
    ' "$1"
}

# The terminal download is its own component, and carries the same libraries.
filed_under_cli() {
    awk -v want="$2" '
        /^if\(CMAKE_INSTALL_COMPONENT STREQUAL "/ {
            component = $0
            sub(/.*STREQUAL "/, "", component)
            sub(/".*/, "", component)
        }
        index($0, want) && component == "cli" { seen = 1 }
        END { exit seen ? 0 : 1 }
    ' "$1"
}

GENERATED="$HERE/../build/cmake_install.cmake"
if [ -f "$GENERATED" ]; then
    # Named as this system names a shared library, since the tree is this one's.
    case "$(uname -s)" in Darwin) _so=dylib ;; *) _so=so ;; esac
    for _lib in "libllama.$_so" "libggml.$_so" "libggml-base.$_so"; do
        check "$_lib is filed under the crucible component" \
              filed_under_crucible "$GENERATED" "lib/crucible/$_lib"
    done
    check "the crucible binary is filed under the crucible component" \
          filed_under_crucible "$GENERATED" "bin/crucible"
    check "the terminal download carries the engine" \
          filed_under_cli "$GENERATED" "bin/crucible-engine"
    check "and the libraries it needs" \
          filed_under_cli "$GENERATED" "lib/crucible/libllama.$_so"
else
    echo "    (skipped: no configured build tree at build/)"
fi

echo
echo "  the installer sets the program up, and asks the program to do it"

ROOT="$HERE/.."

# The installer once detected the GPU itself, picked a backend, installed a
# Vulkan SDK on every machine and offered several gigabytes of CUDA on some --
# all so that a runtime could be compiled later. That logic is gone and is not
# coming back: what replaced it is one line asking the program, which is the
# only thing that can see what ggml actually registered on this machine.
for _gone in decide_backend cuda_required_for_cap nvcc_version apt_cuda_candidate \
             seed_runtime_source CUDA_NOTE PKGS_VULKAN PKGS_CUDA BACKEND_LIST; do
    check_not "install.sh no longer carries $_gone" \
              grep -q "$_gone" "$ROOT/install.sh"
done
check_not "and takes no --gpu option to argue about" \
          grep -q -- "--gpu" "$ROOT/install.sh"
check_not "it does not go looking for a graphics card itself" \
          grep -q "nvidia-smi" "$ROOT/install.sh"
check_not "the Windows installer does not either" \
          grep -q "Win32_VideoController\|Resolve-Runtime" "$ROOT/install.ps1"

# What it does instead. A fresh install that cannot load a model until someone
# finds the settings screen is not an install, so the backends go on with the
# program -- by asking the binary, which answers from the hardware rather than
# from a guess made in shell.
check     "it installs the compute runtimes by default" \
          grep -q "INSTALL_RUNTIMES=1" "$ROOT/install.sh"
check     "by asking the program, not by deciding for itself" \
          grep -q -- "--install-runtimes" "$ROOT/install.sh"
check     "and --no-runtimes opts out" \
          grep -q -- "--no-runtimes" "$ROOT/install.sh"
check     "the Windows installer does the same" \
          grep -q -- "--install-runtimes" "$ROOT/install.ps1"
check     "and takes -NoRuntimes" \
          grep -q -- "NoRuntimes" "$ROOT/install.ps1"

# An update usually finds the runtimes and the fine-tuner already in place, and
# the program says so with exit code 2. Read as a failure, every update over a
# current install warned that both were missing.
fake_crucible_exits() {
    mkdir -p "$TMP/prefix/bin"
    printf '#!/bin/sh\nexit %s\n' "$1" > "$TMP/prefix/bin/crucible"
    chmod +x "$TMP/prefix/bin/crucible"
}
ready_after() {   # install function, the variable it sets, the exit code to fake
    local fn="$1" var="$2"
    fake_crucible_exits "$3"
    ( PREFIX="$TMP/prefix"; INSTALL_RUNTIMES=1; INSTALL_TRAINER=1; TRAINER_FLAVOR=""
      "$fn" > /dev/null 2>&1; printf '%s' "${!var}" )
}
check_eq "runtimes already in place count as ready" \
         "$(ready_after install_runtimes RUNTIMES_READY 2)" "1"
check_eq "and so does a fine-tuner already in place" \
         "$(ready_after install_trainer TRAINER_READY 2)" "1"
check_eq "a runtime that failed does not" \
         "$(ready_after install_runtimes RUNTIMES_READY 1)" "0"
check_eq "nor does a fine-tuner that failed" \
         "$(ready_after install_trainer TRAINER_READY 1)" "0"
check_eq "the Windows installer reads 2 the same way, for both" \
         "$(grep -c 'LASTEXITCODE -eq 0 -or \$LASTEXITCODE -eq 2' "$ROOT/install.ps1")" "2"

# The program's own SDK advice is what replaced all of it: refuse before the
# build rather than fail inside it, and name the command for the package
# manager this machine actually has.
check     "the program names the tool each backend needs" \
          grep -q "required_tool" "$ROOT/src/runtime/backend.cpp"
check     "and the command that would install it" \
          grep -q "install_hint" "$ROOT/include/crucible/runtime/backend.hpp"

# What it does install: the program, and the directories the program will use.
check     "the installer creates the directories the program keeps files in" \
          grep -q "^make_directories() {" "$ROOT/install.sh"
for _dir in CONFIG_DIR DATA_DIR MODELS_DIR; do
    check "  $_dir" grep -qF -- "\"\$$_dir\"" "$ROOT/install.sh"
done
check     "and the Windows one creates the same three" \
          grep -q 'New-Item .*-Path \$ConfigDir, \$DataDir, \$ModelsDir' "$ROOT/install.ps1"

echo
echo "  the dry run and the summary say what the install does"

# --check once ended every run with "No compute runtime is installed", right
# under the line saying the runtimes would be installed; and it, like the
# closing summary, named the default models folder whatever the config said.
# Run here for real, against a config of its own, in a child that is not in
# library mode.
DRY="$TMP/dry"
mkdir -p "$DRY/config/crucible"
dry_run() {
    CRUCIBLE_INSTALL_LIB= XDG_CONFIG_HOME="$DRY/config" XDG_DATA_HOME="$DRY/data" \
        XDG_CACHE_HOME="$DRY/cache" NO_COLOR=1 \
        bash "$ROOT/install.sh" --check --no-deps --prefix "$DRY/prefix" "$@" 2>&1
}
DRY_OUT="$(dry_run)"
check     "the dry run says the runtimes would be installed" \
          grep -q "runtimes   : the compute backends this machine can use" <<< "$DRY_OUT"
check_not "and never, under it, that none is" \
          grep -qi "no compute runtime" <<< "$DRY_OUT"
check     "it names Crucible's own Python, which every install fetches" \
          grep -q "python     : Crucible's own" <<< "$DRY_OUT"
check     "and says --no-runtimes skips them" \
          grep -q "runtimes   : skipped (--no-runtimes)" <<< "$(dry_run --no-runtimes)"
check     "with no config, the models folder is the default" \
          grep -qF "models     : $DRY/data/crucible/models" <<< "$DRY_OUT"
printf '{\n  "models_dir": "/srv/llm/gguf",\n  "router": {}\n}\n' > "$DRY/config/crucible/config.json"
check     "with one, it is the folder the config names" \
          grep -qF "models     : /srv/llm/gguf" <<< "$(dry_run)"
check     "and so is the one the closing summary names" \
          grep -q "models        %s.*configured_models_dir" "$ROOT/install.sh"
check_not "which no longer prints the default in its place" \
          grep -q "models        %s.*MODELS_DIR" "$ROOT/install.sh"

# Read the way the program reads it: Config::resolved_models_dir.
models_from() {   # the config's text -> the folder
    ( CONFIG_DIR="$DRY/one"; MODELS_DIR="/default/models"; HOME="/home/someone"
      mkdir -p "$CONFIG_DIR"; printf '%s' "$1" > "$CONFIG_DIR/config.json"
      configured_models_dir )
}
check_eq  "no config at all is the default" \
          "$( CONFIG_DIR="$DRY/none"; MODELS_DIR="/default/models"; configured_models_dir )" "/default/models"
check_eq  "nor is a config without models_dir" "$(models_from '{"router": {}}')" "/default/models"
check_eq  "nor an empty one" "$(models_from '{"models_dir": ""}')" "/default/models"
check_eq  "~ is the home folder" "$(models_from '{"models_dir": "~/llm"}')" "/home/someone/llm"
check_eq  "a config written on one line is read too" \
          "$(models_from '{"models_dir":"/a/b","router":{}}')" "/a/b"
check_eq  "escapes are undone" "$(models_from '{"models_dir": "/a \"q\" b\\c"}')" '/a "q" b\c'
check_eq  "the note that names models_dir is not taken for it" \
          "$(models_from '{"$schema_note": "Models live in \"models_dir\"; each", "models_dir": "/real"}')" "/real"

# The usage text says what the install does, and its examples run.
USAGE="$(CRUCIBLE_INSTALL_LIB= bash "$ROOT/install.sh" --help 2>&1)"
check_not "the usage no longer says runtimes are none of an installer's business" \
          grep -qi "installer's business" <<< "$USAGE"
check     "it says the install fetches them" \
          grep -q "the compute runtimes this machine can use" <<< "$USAGE"
# git keeps install.sh 100644, so ./install.sh is "permission denied" in a clone.
check_not "nothing says to run ./install.sh, which git keeps unexecutable" \
          grep -rqF -- "./install.sh" "$ROOT/install.sh" "$ROOT/install.ps1" "$ROOT/README.md" "$ROOT/docs"
check     "the examples run it with bash" \
          grep -qF "bash install.sh --prefix" <<< "$USAGE"

# install.ps1 cannot be run here, so it is read: its -Check names the same
# parts, and both of its lists read the models folder from the config. And a
# script file is refused by Windows' default execution policy, so it does not
# say to run .\install.ps1 bare.
check     "install.ps1's dry run names Python" \
          grep -q 'Write-Note "python     :' "$ROOT/install.ps1"
check     "and the runtimes, or that -NoRuntimes skips them" \
          grep -q 'Write-Note "runtimes   :.*skipped (-NoRuntimes)' "$ROOT/install.ps1"
check     "and the fine-tuner" \
          grep -q 'Write-Note "fine-tuner :' "$ROOT/install.ps1"
check     "its dry run and its summary name the models folder from the config" \
          test "$(grep -c '\$(Get-ModelsDir)' "$ROOT/install.ps1")" -eq 2
check_not "and neither names the default in its place" \
          grep -qE 'models     : \$ModelsDir|models        \$ModelsDir' "$ROOT/install.ps1"
check     "its summary says whether Python is ready, as install.sh's does" \
          grep -q 'python        ready' "$ROOT/install.ps1"
check     "it says how to run it as a file" \
          grep -qF -- '-ExecutionPolicy Bypass -File .\install.ps1' "$ROOT/install.ps1"

echo
echo "  a waterfall, with one bar under it"

# Everything the install does goes by above the bar: a heading for each part,
# what was found and installed, and every line the tools it runs print. The
# bar stays on the bottom row, and there is one of it from start to end.
check     "a part announces itself with a heading" \
          grep -qF "printf '%s==>%s %s%s%s\\n'" "$ROOT/install.sh"
WATER="$( PROGRESS_ON=1; IS_TTY=0; LOG_LAST=0; STEP_NUM=1; STEP_PCT=0
          info "found a compiler"; ok "cloned main"; muted "a quieter note"; warn "a warning" )"
check     "what was found is said while the bar is up" grep -q "found a compiler" <<< "$WATER"
check     "and what was done"                          grep -q "cloned main"      <<< "$WATER"
check     "and the quieter notes"                      grep -q "a quieter note"   <<< "$WATER"
check     "and a warning, as ever"                     grep -q "a warning"        <<< "$WATER"

# A line goes in above the bar, and the bar goes back under it as it was.
ABOVE="$( IS_TTY=1; PROGRESS_ON=1; BLOCK_SHOWN=1; BAR_TEXT="THE-BAR"; C_RESET=""
          say_line "" "a line of output" )"
check     "a line is written above the bar" \
          grep -q "a line of output" <<< "$ABOVE"
check_eq  "and the bar is drawn again under it" \
          "$(printf '%s' "$ABOVE" | tail -n 1)" "THE-BAR"

# What a command says, through stream_command: each new thing once, a line
# that only moves a number on moves the bar instead, and the parts a command
# names first each take their share of it.
cat > "$TMP/talker" <<'TALK'
#!/bin/sh
echo "Installing compute runtimes: cpu cuda"
echo "  cpu: downloading runtime-cpu-x.tar.gz (12.0 MB) from github.com"
echo "  cpu: downloading 0 B of 12.0 MB"
echo "  cpu: downloading 1.0 MB of 12.0 MB"
echo "  cpu: downloading 6.0 MB of 12.0 MB"
echo "  cpu ready"
echo "  cuda: downloading 2.0 MB of 4.0 MB"
echo "  installing torch (797.2 MB)  12%"
echo "  cuda was not installed: no luck" >&2
exit 3
TALK
chmod +x "$TMP/talker"
STREAM_LOG="$TMP/talker.log"; : > "$STREAM_LOG"
PROGRESS_ON=1; IS_TTY=0; LOG_LAST=0; STEP_NUM=7; STEP_PCT=0; PHASE_LABEL="x"
phase 100 "fetching runtimes" > /dev/null
# install.sh, sourced above, turned errexit on: the status is caught, not left
# to end this script.
TALK_STATUS=0
stream_command "$TMP/talker" > "$TMP/talked" || TALK_STATUS=$?
STREAM_LOG=""
check_eq  "a command's exit status comes back through it"   "$TALK_STATUS" "3"
check     "each download is named in the waterfall" \
          grep -q "cpu: downloading runtime-cpu-x.tar.gz (12.0 MB) from github.com" "$TMP/talked"
check     "the first of a run of progress lines is shown" \
          grep -q "cpu: downloading 0 B of 12.0 MB" "$TMP/talked"
check_not "and the rest of the run moves the bar instead, whatever unit it is in" \
          grep -qE "cpu: downloading (1|6).0 MB of 12.0 MB" "$TMP/talked"
check     "what the command said on stderr is there too" \
          grep -q "cuda was not installed: no luck" "$TMP/talked"
check_eq  "every line is kept for when something fails" \
          "$(grep -c '' "$TMP/talker.log")" "9"
check_eq  "the bar moved across both parts, to cuda's half way" "$STEP_PCT" "75"
check_eq  "the label beside the bar has no percentage of its own" \
          "$PHASE_LABEL" "installing torch (797.2 MB)"
PROGRESS_ON=0; STEP_NUM=0; STEP_PCT=0

# A quiet command still gets a moving clock: the bar is redrawn when no line
# has come for half a second. Whatever part of a line had come by then is
# kept, not lost, so a line written in two halves still arrives whole.
if [ "${BASH_VERSINFO[0]}" -ge 4 ]; then
    printf '#!/bin/sh\nprintf "first half, "\nsleep 1.2\nprintf "second half\\n"\n' > "$TMP/halves"
    chmod +x "$TMP/halves"
    STREAM_LOG="$TMP/halves.log"; : > "$STREAM_LOG"
    ( IS_TTY=1; PROGRESS_ON=1; BLOCK_SHOWN=0; STEP_NUM=1; STEP_PCT=0; PHASE_START=0; TERM_COLS=80
      stream_command "$TMP/halves" ) > "$TMP/halves.out" 2>&1 || true
    STREAM_LOG=""
    check_eq  "a line that came in two halves arrives whole" \
              "$(cat "$TMP/halves.log")" "first half, second half"
    check     "and the bar was redrawn while it waited" \
              test "$(grep -o 'install' "$TMP/halves.out" | wc -l)" -ge 3
fi

# A part that is left out gives its share of the bar to the build, so the bar
# still reaches its end where the install does.
LEFT_OUT="$( INSTALL_RUNTIMES=0; INSTALL_TRAINER=0; weigh_steps
             _sum=0; for ((_w = 1; _w <= STEP_TOTAL; _w++)); do _sum=$((_sum + STEP_WEIGHTS[_w])); done
             printf '%s %s %s %s' "${STEP_WEIGHTS[7]}" "${STEP_WEIGHTS[8]}" "${STEP_WEIGHTS[BUILD_STEP]}" "$_sum" )"
check_eq  "--no-runtimes and --no-trainer give their share to the build" \
          "$LEFT_OUT" "0 0 $(( STEP_WEIGHTS[BUILD_STEP] + STEP_WEIGHTS[7] + STEP_WEIGHTS[8] )) 100"

# Python, the runtimes and the fine-tuner used to take the bar down and print
# their own progress under it, a second display after the first. They run
# under the same bar now, and the program prints plain lines when its output
# is read by something other than a person.
for _part in install_python install_runtimes install_trainer; do
    check_not "$_part runs under the one bar" \
              bash -c 'sed -n "/^$1()/,/^}/p" "$2" | grep -q progress_end' _ "$_part" "$ROOT/install.sh"
    check     "and streams what the program says" \
              bash -c 'sed -n "/^$1()/,/^}/p" "$2" | grep -q stream_command' _ "$_part" "$ROOT/install.sh"
done
check     "the program redraws in place only for a person at a terminal" \
          grep -q "stdout_is_a_terminal" "$ROOT/include/crucible/app/progress_line.hpp"
check     "Windows draws one bar too" \
          grep -q "function Show-Bar" "$ROOT/install.ps1"
# Same trap, same fix: a bar padded to a width the window does not have wraps,
# and a wrapped bar can never be rewritten in place.
check     "and measures the console rather than assuming a width" \
          grep -q 'RawUI.WindowSize.Width' "$ROOT/install.ps1"
check_not "with no hard-coded row width left to be wrong about" \
          grep -qE "PadRight\(78\)|' \* 78" "$ROOT/install.ps1"
check     "and writes its waterfall above it" \
          grep -q '^function Write-Line' "$ROOT/install.ps1"
check     "with every note going the same way" \
          grep -q "^function Write-Note (\$Message) { Write-Line " "$ROOT/install.ps1"
check     "and what the programs it runs say" \
          test "$(grep -c 'Invoke-Streamed (Join-Path \$binDir' "$ROOT/install.ps1")" -eq 3
check_not "with no second display for Python, the runtimes or the fine-tuner" \
          grep -q "^        Stop-Progress" "$ROOT/install.ps1"

# The closing text. No "Next:" list -- it told you to go and build a runtime,
# put models somewhere and assign them, which is the program's first-run job
# and not something to read once at the end of an install and then scroll past.
check_not "no next-steps list at the end of the install" \
          grep -q "Next:" "$ROOT/install.sh"
check_not "and no note about a GPU backend it did not install" \
          grep -q "About the GPU backend" "$ROOT/install.sh"

echo
echo "  install and uninstall are each one line"

# Symmetry is the point: whatever you typed to put it there, the same command
# with --uninstall takes it away -- including from a machine where the binary
# is too broken to uninstall itself.
check     "the installer documents its own uninstall one-liner" \
          grep -qF -- 'bash -s -- --uninstall' "$ROOT/install.sh"
check     "and prints it when the install finishes" \
          grep -qF -- 'To remove it:' "$ROOT/install.sh"
check     "the README gives the same two lines" \
          grep -qF -- 'bash -s -- --uninstall' "$ROOT/README.md"
check     "including the PowerShell spelling, which iex cannot express alone" \
          grep -qF -- 'scriptblock]::Create((irm' "$ROOT/README.md"
check     "and the Windows installer prints it too" \
          grep -qF -- 'scriptblock]::Create((irm' "$ROOT/install.ps1"

echo
echo "  the tagline"

# One sentence, in four places, and they have to agree.
TAGLINE="An all in one local AI workshop."
for _where in install.sh install.ps1 src/app/cli.cpp README.md; do
    check "$_where carries the tagline" \
          grep -qF -- "$TAGLINE" "$ROOT/$_where"
done
for _old in "a local forge" "a local LLM engine that delegates" "an AI workshop on your machine"; do
    check_not "and nowhere still says \"$_old\"" \
              grep -rqF -- "$_old" "$ROOT/install.sh" "$ROOT/install.ps1" \
                   "$ROOT/src" "$ROOT/README.md"
done

echo
echo "  one mark, and it is a flame"

# The program used to be drawn as a crucible: a pot on a stand with a fire under
# it, copied by hand into the banner, both installers, the README and the
# terminal sprite. Five copies of one picture, which is four too many to keep in
# step -- and the desktop window and the launcher icon had already moved on to
# the flame.
#
# These pin the removal rather than the drawing. The vessel is gone from every
# file that carried it, and every place that shows a mark shows the same one.
ROOT="$HERE/.."

# The pot's rim and its stand, and the flame that was drawn out of slashes and
# parentheses after it. Distinctive enough that no ordinary line of prose, shell
# or C++ contains them, and the pieces most likely to be left behind by a
# half-finished edit.
# This file is excluded because it is the one place they are still written down:
# the patterns above are what it is looking for.
for _art in ",-----------," "'-----------'" "\\_______/" "(/^\\)" \
            "( (  ) )" "\\__/" "\\ \\/ /" "(  /\\  )"; do
    check_not "no file still draws \"$_art\"" \
              grep -rqF --exclude=test_install.sh -- "$_art" \
                   "$ROOT/src" "$ROOT/include" "$ROOT/tests" \
                   "$ROOT/README.md" "$ROOT/install.sh" "$ROOT/install.ps1"
done

# The still mark is packaging/flame.txt, pasted into four places. Checked by a
# row of the drawing rather than by the whole thing: a row is enough to tell a
# stale copy from a current one, and the whole art in a test file is a fifth
# copy to keep in step.
FLAME_ROW="$(sed -n '7p' "$ROOT/packaging/flame.txt")"
check_not "the mark exists to be pasted from" [ -z "$FLAME_ROW" ]
for _where in install.sh install.ps1 src/app/cli.cpp README.md; do
    check "$_where carries the flame from packaging/flame.txt" \
          grep -qF -- "$FLAME_ROW" "$ROOT/$_where"
done

# Braille is not ASCII, so the program has to put the console into UTF-8 before
# printing the banner. Without this the Windows console renders every byte of
# every glyph as its own question mark, which is the first thing a Windows user
# would see.
check     "the binary sets the console to UTF-8 before printing" \
          grep -q "use_utf8_console" "$ROOT/src/gui/main.cpp"
check     "and the Windows installer does the same for itself" \
          grep -q "OutputEncoding" "$ROOT/install.ps1"

# One piece of artwork, four files, one script. The mark used to be vector
# shapes generated from theme.cpp's own control points, and the check here was
# that the two agreed; the mark is a drawing now, and what has to agree is that
# every icon still comes from it rather than from whichever copy somebody
# happened to edit.
check     "the icons are generated rather than drawn by hand" \
          test -f "$ROOT/packaging/icons/make_icons.py"
for _icon in crucible.png crucible.ico crucible.svg crucible-mark.rgba; do
    check "$_icon is there for the installers and the window" \
          test -s "$ROOT/packaging/icons/$_icon"
done
check     "the menu icon says it is generated, so nobody hand-edits it" \
          grep -q "make_icons.py" "$ROOT/packaging/icons/crucible.svg"
# The SVG, because a webview can draw one of those. It used to be raw pixels
# because nothing in the old ImGui window could decode anything else.
check     "the window's mark is compiled in" \
          grep -q "crucible.svg" "$ROOT/cmake/CrucibleDependencies.cmake"
check     "and the page is given it as a data URI" \
          grep -q "mark_data_uri" "$ROOT/src/gui/window.cpp"
# A build without the artwork has to keep working.
check     "with a fallback when there is no artwork compiled in" \
          grep -q "CRUCIBLE_HAS_EMBEDDED_MARK" "$ROOT/src/gui/window.cpp"

echo "  and there is a download that needs no compiler at all"
# The other kind of installer: a file you double-click. The one-line install
# compiles from source, which is right for a program that also compiles its own
# compute backends and wrong as the only way in -- it wants a toolchain, twenty
# minutes and a terminal. These three are built and opened on every push, and a
# tag publishes the ones built for its commit rather than building them again,
# for the first time, as the release goes out.
REL="$ROOT/.github/workflows/release.yml"
BLD="$ROOT/.github/workflows/build.yml"
check     "every push builds them" \
          grep -q '^  setup:$' "$BLD"
check     "a tag is what publishes them" \
          grep -q 'tags: \["v\*"\]' "$REL"
check     "the ones built for its commit" \
          grep -q 'run-id: ${{ needs.checked.outputs.run }}' "$REL"
check     "and only while all six are still there to publish" \
          grep -q 'if \[ "${have:-0}" = 6 \]' "$REL"
for _name in Crucible-macOS Crucible-Windows Crucible-Linux Crucible-CLI-macOS Crucible-CLI-Windows Crucible-CLI-Linux; do
    check "  $_name is one of them" grep -q "== \"$_name\"" "$REL"
done
check     "and they can be built by hand without publishing anything" \
          grep -q 'workflow_dispatch' "$BLD"

# macOS: a disk image with an application in it, and the bundle is
# self-contained rather than the launcher install.sh writes -- there is no
# prefix on a machine that has only just downloaded this.
# -x rather than -f: these are run as commands, and a script that ships without
# its executable bit is a release that does not build. The bit lives in git's
# index, which is the copy CI checks out.
check     "macOS builds a disk image" \
          test -x "$ROOT/packaging/macos/dmg.sh"
check     "the bundle carries llama.cpp's libraries inside it" \
          grep -q 'cp -a "$PREFIX/lib/crucible" "$APP/Contents/lib/crucible"' \
               "$ROOT/packaging/macos/dmg.sh"
# @loader_path/../lib/crucible, which is what the binary was linked with: put
# the libraries anywhere else in the bundle and it does not start.
check     "in the one place the binary's own search path looks" \
          grep -q 'loader_path' "$ROOT/CMakeLists.txt"
# Ad hoc is not unsigned. A bundle nothing seals is "damaged" to Gatekeeper
# once it has been downloaded, and damaged has no Open Anyway -- which is what
# the 0.8.0 image was, and somebody had to build from source to get past it.
check     "the bundle is signed ad hoc, each library and then the whole" \
          grep -q 'codesign --force --sign - --timestamp=none "$APP"$' "$ROOT/packaging/macos/dmg.sh"
check     "and checked as Gatekeeper will check it" \
          grep -q 'codesign --verify --deep --strict' "$ROOT/packaging/macos/dmg.sh"
check     "the image says how to get past Gatekeeper, the way current macOS asks" \
          grep -q 'Privacy & Security' "$ROOT/packaging/macos/dmg.sh"
check     "and the workflow opens the image rather than trusting it built" \
          grep -q 'hdiutil attach' "$BLD"
check     "verifies the signature on what it opened" \
          grep -q 'codesign --verify --deep --strict --verbose=2 /tmp/crucible-dmg/Crucible.app' "$BLD"
check     "and starts the program in it" \
          grep -q 'Crucible.app/Contents/MacOS/Crucible --version' "$BLD"

# Windows: a setup .exe, per-user so there is no administrator prompt.
check     "Windows builds a setup program" \
          test -f "$ROOT/packaging/windows/crucible.iss"
check     "it installs without asking for administrator" \
          grep -q '^PrivilegesRequired=lowest$' "$ROOT/packaging/windows/crucible.iss"
check     "it makes a Start Menu shortcut" \
          grep -q '{group}\\Crucible' "$ROOT/packaging/windows/crucible.iss"
check     "and offers a Desktop one, which is what gets pinned" \
          grep -q '{userdesktop}\\Crucible' "$ROOT/packaging/windows/crucible.iss"
# Uninstalling the program is not a request to delete the models.
check     "uninstalling it leaves the config and the models alone" \
          grep -q 'dirifempty' "$ROOT/packaging/windows/crucible.iss"

# Linux: one file, no install step, no root.
check     "Linux builds an AppImage" \
          test -x "$ROOT/packaging/linux/appimage.sh"
check     "the AppDir keeps the install layout, so the RPATH still resolves" \
          grep -q 'cp -a "$PREFIX/lib" "$APPDIR/usr/lib"' "$ROOT/packaging/linux/appimage.sh"
# WebKitGTK is the window and is deliberately not carried: it is a stack, not
# a library, and half of it copied in is an AppImage that starts and shows
# nothing. So the build refuses to package a binary without it, and the
# launcher says which package is missing rather than letting the loader do it.
check     "the AppImage refuses to package a binary with no window in it" \
          grep -q 'is not linked against WebKitGTK' "$ROOT/packaging/linux/appimage.sh"
check     "and the launcher names the package instead of failing in the loader" \
          grep -q 'libwebkit2gtk-4.1-0' "$ROOT/packaging/linux/appimage.sh"
check     "appimagetool is run in the way that works without FUSE" \
          grep -q 'appimage-extract-and-run' "$ROOT/packaging/linux/appimage.sh"
check     "the Exec in the AppDir is a bare name, not an install path" \
          grep -q "CRUCIBLE_GUI_EXEC@|crucible|" "$ROOT/packaging/linux/appimage.sh"

echo "  on Windows the program's strings are UTF-8, as they are everywhere else"
# Without it, MSVC's std::filesystem reads a path in the ANSI code page, and a
# folder with an accented letter anywhere in it is "not there".
check     "the Windows manifest asks for the UTF-8 code page" \
          grep -q '<activeCodePage xmlns="http://schemas.microsoft.com/SMI/2019/WindowsSettings">UTF-8</activeCodePage>' \
          "$ROOT/packaging/windows/crucible.manifest"
check     "and the program is built with it" \
          grep -q 'crucible_utf8_manifest(crucible)' "$ROOT/CMakeLists.txt"
check     "and so are the tests, which check it" \
          grep -q 'crucible_utf8_manifest(crucible_tests)' "$ROOT/CMakeLists.txt"
check     "a compiler other than MSVC gets it as a resource" \
          grep -q '1 24 "crucible.manifest"' "$ROOT/packaging/windows/manifest.rc"
# mt.exe parses the manifest strictly and fails the link over anything that is
# not well-formed XML -- a "--" inside its comment did exactly that once. No
# parser is assumed here, so the one rule that bit is checked by hand.
check_not "and its comment has no double hyphen, which XML forbids there" \
          sh -c "grep -v '<!--' '$ROOT/packaging/windows/crucible.manifest' | grep -v -- '-->' | grep -q -- '--'"

echo "  one version number, and a way to hear about the next one"
# Crucible installs by compiling, so a copy of it is a snapshot of whatever main
# looked like that afternoon and nothing on the machine says otherwise. The
# check exists so a fix for a crash reaches the person who hit the crash.
# The project's own VERSION line, not cmake_minimum_required's.
VERSION="$(awk '/^project\(crucible/,/LANGUAGES/ { if ($1 == "VERSION") print $2 }' \
           "$ROOT/CMakeLists.txt")"
check     "CMakeLists names a version" \
          test -n "$VERSION"
check     "the binary is compiled with it, rather than a copy" \
          grep -q 'CRUCIBLE_VERSION="${CRUCIBLE_VERSION}"' "$ROOT/CMakeLists.txt"
check     "which is those numbers and a pre-release's suffix, if any" \
          grep -qF 'set(CRUCIBLE_VERSION "${PROJECT_VERSION}${CRUCIBLE_VERSION_SUFFIX}")' "$ROOT/CMakeLists.txt"
# Two packaging defaults carry a literal, used only when nothing passes one in.
# They drift silently, and a .dmg that calls itself 0.1.0 is a Mac that will not
# replace it with the newer copy.
check     "the macOS packaging default matches it" \
          grep -qF "VERSION=\"\${3:-$VERSION}\"" "$ROOT/packaging/macos/dmg.sh"
check     "so does the Windows one" \
          grep -qF "#define Version \"$VERSION\"" "$ROOT/packaging/windows/crucible.iss"
# The installers ask the binary rather than keeping their own copy.
check     "install.sh reports the version it just installed" \
          grep -q 'installed_version=' "$ROOT/install.sh"
check     "and the macOS bundle takes its plist version from the binary too" \
          grep -qF '<key>CFBundleVersion</key><string>${version%%-*}</string>' "$ROOT/install.sh"
check     "install.ps1 reports it as well" \
          grep -q "crucible.exe') --version" "$ROOT/install.ps1"

check     "the update check asks GitHub for the newest release" \
          grep -q 'api.github.com/repos/' "$ROOT/src/app/update.cpp"
check     "and points at the same repository the installers are fetched from" \
          grep -q 'mattsaund/Crucible' "$ROOT/src/app/update.cpp"
check     "the notice hands over the one-line install, which is the update" \
          grep -q 'install.sh | bash' "$ROOT/src/app/update.cpp"
check     "including the PowerShell one on Windows" \
          grep -q 'install.ps1 | iex' "$ROOT/src/app/update.cpp"
# It can be turned off, and a release tag is what publishes the thing it finds.
check     "there is a setting to turn it off" \
          grep -q 'check_updates' "$ROOT/include/crucible/config/config.hpp"
check     "a v-tag is what builds the installers it points at" \
          grep -q 'tags: \["v\*"\]' "$ROOT/.github/workflows/release.yml"
check     "and the README says how to update" \
          grep -q '\*\*Updating:\*\*' "$ROOT/README.md"
# A version nobody wrote down is a number that went up. This is the forcing
# function: bumping CMakeLists without saying what changed fails here.
check     "the changelog has an entry for the version being shipped" \
          grep -q "^## $VERSION" "$ROOT/CHANGELOG.md"

echo "  a release's tag can be built"
# Crucible's update hands an install built from source the one-line install
# with --branch and the tag the check found: main can be ahead of the newest
# release (a pre-release), or behind the newest pre-release somebody ticked
# the box for. A fresh clone and an earlier one both have to take a tag.
# A repository of three commits: v1.0.0-pre.4, then main, then v1.0.0-pre.5.
tagged_git() {
    git -c user.name=crucible -c user.email=tests@example.invalid -c commit.gpgsign=false \
        -c tag.gpgsign=false -c core.hooksPath=/dev/null "$@"
}
ORIGIN="$TMP/origin"
mkdir -p "$ORIGIN"
tagged_git -C "$ORIGIN" init -q
tagged_git -C "$ORIGIN" checkout -q -b main
tagged_git -C "$ORIGIN" commit -q --allow-empty -m "pre.4"
tagged_git -C "$ORIGIN" tag -a v1.0.0-pre.4 -m "1.0.0-pre.4"
pre4="$(git -C "$ORIGIN" rev-parse HEAD)"
tagged_git -C "$ORIGIN" commit -q --allow-empty -m "after it"
tip="$(git -C "$ORIGIN" rev-parse HEAD)"
tagged_git -C "$ORIGIN" checkout -q -b later
tagged_git -C "$ORIGIN" commit -q --allow-empty -m "pre.5"
tagged_git -C "$ORIGIN" tag -a v1.0.0-pre.5 -m "1.0.0-pre.5"
pre5="$(git -C "$ORIGIN" rev-parse HEAD)"
tagged_git -C "$ORIGIN" checkout -q main
# Three commits, or every comparison below is of nothing with nothing.
three_commits() { [ ${#pre4} -ge 40 ] && [ ${#tip} -ge 40 ] && [ ${#pre5} -ge 40 ] && [ "$pre4" != "$tip" ]; }
check     "the repository for it has its three commits" three_commits
# file://, since a plain path is cloned whole and --depth ignored.
( git_clone_with_progress "file://$ORIGIN" "$TMP/fresh" "v1.0.0-pre.4" ) >/dev/null 2>&1
check_eq  "a fresh install clones the tag it is given" \
          "$(git -C "$TMP/fresh" rev-parse HEAD 2>/dev/null)" "$pre4"
git clone -q --depth 1 --branch main "file://$ORIGIN" "$TMP/earlier" >/dev/null 2>&1
check_eq  "an earlier install starts on main" "$(git -C "$TMP/earlier" rev-parse HEAD 2>/dev/null)" "$tip"
check     "and is moved to an older release's tag" update_clone "$TMP/earlier" "v1.0.0-pre.4"
check_eq  "which is what it then builds" "$(git -C "$TMP/earlier" rev-parse HEAD 2>/dev/null)" "$pre4"
check     "or to a newer one main has not reached" update_clone "$TMP/earlier" "v1.0.0-pre.5"
check_eq  "the same way" "$(git -C "$TMP/earlier" rev-parse HEAD 2>/dev/null)" "$pre5"
check     "and back to main" update_clone "$TMP/earlier" "main"
check_eq  "at main's newest" "$(git -C "$TMP/earlier" rev-parse HEAD 2>/dev/null)" "$tip"
check_not "a tag that is not there fails rather than building what was" \
          update_clone "$TMP/earlier" "v9.9.9"
check     "install.sh takes --branch" grep -qF -- '--branch)    BRANCH=' "$ROOT/install.sh"
check     "and install.ps1 -Branch, for the same clone and fetch" \
          grep -qF -- "'--branch', \$Branch" "$ROOT/install.ps1"

echo "  a release waits for nothing twice"

# main gets next's files as a commit of its own. The same files are not
# checked again, and the release takes the installers of the run that
# checked them, found by the files rather than the commit.
WF="$ROOT/.github/workflows"
check     "build.yml looks for the same files passed first" grep -q "name: Same files passed" "$WF/build.yml"
check_eq  "and every other job waits on that and skips when they did" \
          "$(grep -c "if: needs.same.outputs.run == ''" "$WF/build.yml")" "6"
check     "only on a push straight to a branch, not when the release calls it" \
          grep -qF '[ "${{ github.workflow }}" = build ]' "$WF/build.yml"
check     "the release finds installers by the files as well as the commit" \
          grep -q 'commits/$sha" --jq .commit.tree.sha' "$WF/release.yml"
# A llama.cpp move on next starts its runtimes beside the checks, kept in a
# draft the app cannot see, where the release looks first.
check     "runtimes build on next when llama.cpp moves" \
          grep -q "      - cmake/CrucibleDependencies.cmake" "$WF/runtimes.yml"
check     "into the staging draft" grep -q "gh release create runtimes-staging --repo \"\$GITHUB_REPOSITORY\" --draft" "$WF/runtimes.yml"
check     "which the release takes from first" \
          grep -qF 'sort_by(.tag_name != "runtimes-staging")' "$ROOT/.github/scripts/runtime-have.sh"
# GitHub is short of Macs, and a job it has none for is canceled. A module that
# is there already is only copied, which takes no Mac.
check     "a runtime built already is copied by whatever machine there is" \
          grep -qF "&& 'ubuntu-latest' || matrix.runs-on" "$WF/runtimes.yml"
check_eq  "each run of the checks asks for three Macs and no more" \
          "$(grep -v '^ *#' "$WF/build.yml" | grep -c 'macos-latest')" "3"
check     "with the terminal program's tests on one of them" \
          awk '/^  dmg:/ { on = 1 } /^  setup:/ { on = 0 } on && /cargo test --locked/ { found = 1 } END { exit !found }' "$WF/build.yml"

echo "  a job GitHub had no machine for is asked for again"
for _wf in build release runtimes llama; do
    _name="$(sed -n 's/^name: //p' "$WF/$_wf.yml")"
    check "in the runs of $_name" \
          bash -c 'sed -n "s/^ *workflows: \[\(.*\)\]$/, \1,/p" "$1" | grep -qF ", $2,"' _ "$WF/again.yml" "$_name"
done
check     "and a release asked for again keeps the notes written for it" \
          grep -q 'generate_release_notes: ${{ github.run_attempt == 1 }}' "$WF/release.yml"
check     "and a night without one is not a llama.cpp that failed" \
          grep -qF 'select(.steps | length > 0)' "$ROOT/.github/scripts/llama-which.sh"
# What the scripts decide, with a gh that answers from files.
if command -v jq > /dev/null 2>&1; then
    _gh="$TMP/gh"
    mkdir -p "$_gh/bin"
    cat > "$_gh/bin/gh" <<'FAKE'
#!/bin/bash
if [ "$1" = run ]; then echo "$*" >> "$SAID/asked"; exit 0; fi
filter="" path=""
while [ $# -gt 0 ]; do
    case "$1" in
        --jq)     filter="$2"; shift ;;
        -X|-f|-H) shift ;;
        repos/*)  path="$1" ;;
    esac
    shift
done
case "$path" in
    */releases/assets/*) cat "$SAID/note-${path##*/}" ;;
    */releases*)         jq -r "$filter" "$SAID/releases.json" ;;
    */attempts/*)        jq -r "$filter" "$SAID/jobs.json" ;;
    */workflows/*)       jq -r "$filter" "$SAID/runs.json" ;;
    *)                   jq -r "$filter" "$SAID/run.json" ;;
esac
FAKE
    chmod +x "$_gh/bin/gh"

    # How run 11 ended, the newest run on its branch, and its jobs.
    asked_again() {
        rm -f "$_gh/asked"
        printf '{"conclusion":"%s","run_attempt":2,"workflow_id":7,"event":"push","head_branch":"next"}' "$1" > "$_gh/run.json"
        printf '{"workflow_runs":[{"id":%s}]}' "$2" > "$_gh/runs.json"
        printf '{"jobs":[%s]}' "$3" > "$_gh/jobs.json"
        PATH="$_gh/bin:$PATH" SAID="$_gh" GITHUB_REPOSITORY=o/r \
            bash "$ROOT/.github/scripts/again.sh" 11 "${4:-2}" > /dev/null
        [ -f "$_gh/asked" ]
    }
    _ran='{"name":"Linux","conclusion":"success","runner_id":5,"steps":[{}]}'
    _none='{"name":"Mac","conclusion":"cancelled","runner_id":0,"steps":[]}'
    _hung='{"name":"Mac","conclusion":"cancelled","runner_id":8,"steps":[{}]}'
    _bad='{"name":"Windows","conclusion":"failure","runner_id":6,"steps":[{}]}'
    check     "a run that only wanted for a machine is asked for again" asked_again failure 11 "$_ran,$_none"
    check_eq  "for what did not run, and what waits on it" \
              "$(cat "$_gh/asked" 2> /dev/null)" "run rerun 11 --repo o/r --failed"
    check_not "one with a job that failed is left for somebody to look at" asked_again failure 11 "$_ran,$_none,$_bad"
    check_not "and one with a job that hung" asked_again failure 11 "$_ran,$_none,$_hung"
    check_not "one with a later push after it is left alone" asked_again failure 12 "$_ran,$_none"
    check_not "as is one that was stopped" asked_again "cancelled" 11 "$_ran,$_none"
    check_not "and one that was asked for again already" asked_again failure 11 "$_ran,$_none" 1

    # Two modules on a release and one in the staging draft, where one of the
    # two has another recipe's note.
    recipe_of() { (cd "$_gh" && bash "$ROOT/.github/scripts/runtime-recipe.sh" "$@" | sed -n 's/^RECIPE=//p'); }
    name_of()   { (cd "$_gh" && bash "$ROOT/.github/scripts/runtime-recipe.sh" "$@" | sed -n 's/^ASSET=//p'); }
    on_release() {
        printf '{"name":"%s","id":%s,"state":"uploaded"},{"name":"%s.recipe","id":%s,"state":"uploaded"}' "$1" "$2" "$1" "$3"
    }
    _cpu="$(name_of cpu linux-x64 ubuntu-22.04)"
    _metal="$(name_of metal macos-arm64 macos-latest)"
    _vulkan="$(name_of vulkan linux-x64 ubuntu-22.04)"
    recipe_of cpu linux-x64 ubuntu-22.04 > "$_gh/note-2"
    recipe_of metal macos-arm64 macos-latest > "$_gh/note-4"
    echo "made some other way" > "$_gh/note-6"
    printf '[{"tag_name":"v9.9.9","draft":false,"assets":[%s,%s]},{"tag_name":"runtimes-staging","draft":true,"assets":[%s]},{"tag_name":"v9.9.8","draft":true,"assets":[%s]}]' \
           "$(on_release "$_cpu" 1 2)" "$(on_release "$_vulkan" 5 6)" "$(on_release "$_metal" 3 4)" \
           "$(on_release "$(name_of cpu macos-arm64 macos-latest)" 7 8)" > "$_gh/releases.json"
    recipe_of cpu macos-arm64 macos-latest > "$_gh/note-8"
    check_eq  "a runtime with the same recipe is found where it is, and no other" \
              "$(PATH="$_gh/bin:$PATH" SAID="$_gh" GITHUB_REPOSITORY=o/r GITHUB_OUTPUT=/dev/stdout \
                 bash "$ROOT/.github/scripts/runtime-have.sh" 2> /dev/null)" \
              'at={"cpu-linux-x64":"v9.9.9","metal-macos-arm64":"runtimes-staging"}'
else
    echo "    (no jq here: what the scripts decide is not checked)"
fi

echo "  a runtime can arrive already built"
# Compiling a backend on the machine that runs it is right and slow, and for
# CUDA it needs a multi-gigabyte toolkit first -- which is the part that stops
# people rather than the four minutes. The workflow builds the same modules
# from the same tag; the app downloads them and compiles only what is missing.
RT="$ROOT/.github/workflows/runtimes.yml"
RS="$ROOT/.github/scripts/runtime-recipe.sh"
check     "there is a workflow that builds them" \
          test -f "$RT"
# What a module is made from is written in one place, and the workflow builds
# from it: a module with the same recipe on an earlier release is that module,
# and is taken from there rather than built for an hour again.
check     "the workflow builds from the recipe" \
          grep -q 'runtime-recipe.sh' "$RT"
check     "with the recipe's own flags" \
          grep -q 'done < flags.txt' "$RT"
check     "and takes a module with the same recipe from an earlier release" \
          grep -q 'REUSED=' "$RT"
check     "each module goes out with the note of its recipe" \
          grep -q 'dist/\*.recipe' "$RT"
# A tag builds them inside the installers' run, so the release can wait for
# them. Run on the tag by themselves as well, every backend would build twice.
check     "a tag builds them, in the same run as the installers" \
          grep -q 'uses: ./.github/workflows/runtimes.yml' "$REL"
check     "which is how that workflow is run on a tag" \
          grep -q '^  workflow_call:' "$RT"
check_not "and not on the tag by itself as well" \
          grep -q 'tags:' "$RT"
# The name is the safety mechanism: backend, platform and llama.cpp tag, so a
# module built against another llama.cpp cannot be asked for by accident.
check     "the workflow names assets by backend, platform and tag" \
          grep -q 'runtime-\${backend}-\${platform}-\${tag}' "$RS"
check     "and the app builds the same name" \
          grep -q '"runtime-" + std::string(backend_info(kind).id)' "$ROOT/src/runtime/prebuilt.cpp"
check     "the workflow reads the tag from the file the build reads" \
          grep -q "CRUCIBLE_LLAMA_TAG' cmake/CrucibleDependencies.cmake" "$RT"
# Static cudart is asked for; ggml-cuda links cudart and cuBLAS shared anyway,
# and the app fetches NVIDIA's libraries beside the module (cuda_libraries).
check     "the CUDA module asks for cudart statically" \
          grep -q 'CMAKE_CUDA_RUNTIME_LIBRARY=Static' "$RS"
# llama.cpp's own list of architectures, Turing to Blackwell. An override
# that began at Ampere left every RTX 20 and GTX 16 failing at its first
# kernel, and the app has to know which list a download was built with.
check_not "it builds the architectures llama.cpp chooses" \
          grep -q 'CMAKE_CUDA_ARCHITECTURES' "$RT"
check     "and a CUDA download records which kernels it has" \
          grep -q 'kCudaKernels' "$ROOT/include/crucible/runtime/prebuilt.hpp"
check     "which the CUDA asset's name says, read from that header" \
          grep -q "kCudaKernels = " "$RS"
# One backend failing to build must not take the others with it.
check     "a failed backend does not block the rest" \
          grep -q 'fail-fast: false' "$RT"
# The release went public with the installers half an hour before the
# runtimes were on it, and an install whose llama.cpp tag had moved found
# nothing to download in between. Now the runtimes go on a draft first, and
# the last job adds the installers and publishes it.
check     "and the release takes whatever built" \
          grep -q "if: startsWith(github.ref, 'refs/tags/v') && !cancelled()" "$REL"
check     "on a draft, before anything is published" \
          awk '/^  runtimes-attach:/ { on = 1 } /^  release:/ { on = 0 } on && /draft: true/ { found = 1 }
               END { exit !found }' "$REL"
check     "the release waits for the checks, the installers and the runtimes" \
          grep -q 'needs: \[checked, checks, runtimes-attach\]' "$REL"
# A llama.cpp published as a runtime of its own is what people on the last
# release may run: a release bundling an older one takes them back until there
# is one for this release too, so it is asked for as the release goes out.
check     "and asks for the newer llama.cpp that is out already" \
          awk '/^  newer-llama:/ { on = 1 } on && /needs: release/ { after = 1 } on && /gh workflow run llama.yml/ { asked = 1 }
               END { exit !(after && asked) }' "$REL"
check     "and publishes all three installers or nothing" \
          grep -q 'test -s artifacts/Crucible-Windows/Crucible-Setup.exe' "$REL"
for _asset in Crucible-CLI-Linux/cruciblecli-linux-x86_64.tar.gz Crucible-CLI-macOS/cruciblecli-macos-arm64.tar.gz \
              Crucible-CLI-Windows/cruciblecli-windows-x86_64.zip; do
    check "and the terminal download $_asset" grep -q "test -s artifacts/$_asset" "$REL"
    check "  named as the installers fetch it" grep -q "${_asset#*/}" "$ROOT/install-cli.sh" "$ROOT/install-cli.ps1"
done
check     "and is published only once the runtimes are on it" \
          grep -q "needs.runtimes-attach.result == 'success'" "$REL"
# The checks run in the same run, and gate it: a tag is checked, built and
# published in one go, or left an unseen draft.
check     "and only if the checks passed, here or on the commit before" \
          grep -q "needs.checks.result == 'success'" "$REL"
check     "a tag with a dash in it is a pre-release, never Latest" \
          grep -q "prerelease: \${{ contains(github.ref_name, '-') }}" "$REL"
check     "and a tag does not run CI a second time on its own" \
          grep -q 'branches: \["\*\*"\]' "$ROOT/.github/workflows/build.yml"
# By hand, the runtimes workflow runs on its own and attaches to a tag's
# release itself. Called, the github context is the caller's, so its name is
# what tells the two apart.
check     "run by hand on a tag, the runtimes still attach themselves" \
          grep -q "github.workflow == 'runtimes'" "$RT"
check     "which is that workflow's name" \
          grep -q '^name: runtimes$' "$RT"
check     "and not the name of the run that calls it" \
          grep -q '^name: installers$' "$REL"

# The modules have to depend on the library names Crucible ships. Its own
# libraries are unversioned -- exFAT cannot hold the symlinks a versioned
# soname needs -- so a module asking for libggml-base.so.0 installs, fails to
# dlopen and reads as "installed, no devices". The hook is what prevents that,
# and passing the definitions file instead of the hook is the mistake that
# looks identical in the log and produces modules nobody can load.
check     "the workflow unversions what it builds" \
          grep -q 'CMAKE_PROJECT_INCLUDE=@SRC@/cmake/CrucibleUnversionHook.cmake' "$RS"
check     "the hook defers the sweep until the targets exist" \
          grep -q 'cmake_language(DEFER' "$ROOT/cmake/CrucibleUnversionHook.cmake"
# The runtime builder writes the same hook at runtime, where there is no
# checkout to read one from. Two copies by necessity; this keeps them in step.
check     "and the runtime builder writes the same one" \
          grep -q 'cmake_language(DEFER' "$ROOT/src/runtime/builder.cpp"

check     "a download is tried before the toolchain is" \
          grep -q 'prebuilt::try_install' "$ROOT/src/runtime/builder.cpp"
# The button lives in the page now, and what it needed guarding against is
# unchanged: a machine with no compiler can still ask for a runtime, because
# the answer may be a download. A check against a file that no longer exists
# passes because grep cannot open it, which is not the same as passing.
check     "the page offers to build what is not installed" \
          grep -q 'data-act="runtime-build"' "$ROOT/ui/settings.js"
check_not "and nothing disables that button for want of a compiler" \
          grep -qE 'runtime-build[^>]*buildable' "$ROOT/ui/settings.js"

echo
echo "  a newer llama.cpp arrives without a new Crucible"
LL="$ROOT/.github/workflows/llama.yml"
check     "it is published from the Actions tab with a llama.cpp tag" \
          grep -q 'llama_tag:' "$LL"
check     "built from the release's own source" \
          grep -q 'ref: ${{ needs.which.outputs.sha }}' "$LL"
check     "a model answers on it before it goes out" \
          grep -q 'crucible-smoke --host' "$LL"
check     "as a pre-release that is never Latest" \
          grep -q -- '--prerelease --latest=false' "$LL"
check     "and its backends are built for that llama.cpp" \
          grep -q 'llama_tag: ${{ needs.which.outputs.llama_tag }}' "$LL"
check     "every night looks for one, and by hand asks for any" \
          awk '/^  schedule:/ { night = 1 } /cron: / { at = 1 } /^  workflow_dispatch:/ { hand = 1 }
               END { exit !(night && at && hand) }' "$LL"
check     "what decides is a script that can be run here" \
          test -f "$ROOT/.github/scripts/llama-which.sh"
# Nobody looks at what a night built before the app takes it.
check     "it passes Crucible's own tests before it goes out" \
          grep -q 'ctest --test-dir build' "$LL"
check     "and the ones that ask a model" \
          grep -q 'crucible_tests --models' "$LL"
check     "with the changes this llama.cpp needs in the release's source" \
          grep -q 'packaging/runtime/patch.sh' "$LL"
# With no Mac for the processor's backend there is nothing to ask a model on.
# The job that waits on it stops there and does not fail, or again.yml would
# leave the night alone.
check_eq  "a system whose backend is not there is passed over, and has not failed" \
          "$(awk '/^  publish:/ { on = 0 }
                  /^        id: backend$/ { on = 1; next }
                  on && /^        continue-on-error: true$/ { goes_on = 1 }
                  on && /^      - / { steps++ }
                  on && /^        if: steps.backend.outcome == .success./ { held++ }
                  END { print (goes_on + 0), (steps > 5), (steps - held) }' "$LL")" "1 1 0"
check     "the backends' recipe takes the tag it is given" \
          grep -q 'tag="${LLAMA_TAG:-}"' "$ROOT/.github/scripts/runtime-recipe.sh"
check     "every installer's run packs one and loads it" \
          test "$(grep -c 'bash packaging/runtime/core.sh build dist-runtime' "$ROOT/.github/workflows/build.yml")" = 3
# What is in a download and is not Crucible's says whose it is.
check     "a runtime and the terminal's download say whose libgomp is" \
          test "$(grep -lE '^ *(if ! )?carry_libgomp ' "$ROOT/packaging/runtime/core.sh" "$ROOT/packaging/cli/package.sh" | wc -l)" -eq 2
check     "and the terminal's carries its crates' notices on every system" \
          test "$(grep -l 'cli[/\\]NOTICES.txt' "$ROOT/packaging/cli/package.sh" "$ROOT/.github/workflows/build.yml" | wc -l)" -eq 2
check     "the update check passes over a runtime's release" \
          grep -q "name\[0\] != 'v'" "$ROOT/src/app/update.cpp"

echo
echo "  a downloaded CUDA runtime brings NVIDIA's libraries with it"

# The module links cudart and cuBLAS of one CUDA major version, and the app
# fetches them from NVIDIA by release. If the two drifted, the libraries fetched
# would not be the ones the module asks for, and it would fail to load exactly
# as it did before they were fetched at all. So the workflow does not name a
# release of its own: it reads the app's.
cuda_release() {
    grep -m1 'kRelease' "$ROOT/include/crucible/runtime/cuda_libraries.hpp" \
        | grep -qE '"[0-9]+\.[0-9]+\.[0-9]+"'
}
check     "the app names the CUDA release it fetches libraries from" cuda_release
check     "the libraries come from the CUDA release the module was built with" \
          grep -q "kRelease' include/crucible/runtime/cuda_libraries.hpp" "$RT"
check     "they are fetched when a CUDA runtime is installed" \
          grep -q 'cuda_libraries::fetch' "$ROOT/src/runtime/prebuilt.cpp"
check     "and loaded before the module that needs them" \
          grep -q 'cuda_libraries::preload' "$ROOT/src/runtime/registry.cpp"
# The download comes first on a machine with no nvcc -- that machine is the
# whole reason there is a download.
check     "a missing nvcc is only an error once the download has been tried" \
          awk '/prebuilt::try_install/ { tried = 1 } /is not on PATH, and no prebuilt/ { exit !tried }' \
              "$ROOT/src/runtime/builder.cpp"

echo
echo "  the terminal download installs in one line"

check     "install-cli.sh parses as plain sh" sh -n "$ROOT/install-cli.sh"
check     "every removal in it refuses an empty path" \
          bash -c '! grep -E "rm -[rf]+ \"\$[A-Za-z_]" "$1"' _ "$ROOT/install-cli.sh"
check     "the README gives the one line" \
          grep -q 'install-cli.sh | sh' "$ROOT/README.md"
check     "and the Windows one" \
          grep -q 'install-cli.ps1 | iex' "$ROOT/README.md"
check     "cruciblecli says the same version as the program" \
          bash -c 'grep -q "^version = \"$(sed -n "s/^ *VERSION  *\([0-9.]*\).*/\1/p" "$1/CMakeLists.txt" | head -1)" "$1/cli/Cargo.toml"' _ "$ROOT"

case "$(uname -s)-$(uname -m)" in
    Linux-x86_64) _cli_asset=cruciblecli-linux-x86_64.tar.gz ;;
    Darwin-arm64) _cli_asset=cruciblecli-macos-arm64.tar.gz ;;
    *) _cli_asset="" ;;
esac
if [ -n "$_cli_asset" ]; then
    _cli="$(mktemp -d)"
    mkdir -p "$_cli/home" "$_cli/pack/cruciblecli/bin"
    printf 'keep this line\n' > "$_cli/home/.bashrc"
    printf '#!/bin/sh\necho "cruciblecli 9.9.9"\n' > "$_cli/pack/cruciblecli/bin/cruciblecli"
    cp "$_cli/pack/cruciblecli/bin/cruciblecli" "$_cli/pack/cruciblecli/bin/crucible-engine"
    chmod +x "$_cli/pack/cruciblecli/bin/cruciblecli" "$_cli/pack/cruciblecli/bin/crucible-engine"
    tar -C "$_cli/pack" -czf "$_cli/archive.tar.gz" cruciblecli

    cli_install() {
        env -i HOME="$_cli/home" PATH=/usr/bin:/bin CRUCIBLE_CLI_ARCHIVE="$_cli/archive.tar.gz" \
            sh "$ROOT/install-cli.sh" "$@" >/dev/null 2>&1
    }
    cli_runs()   { "$_cli/home/.local/bin/cruciblecli" --version | grep -q 9.9.9; }
    path_lines() { [ "$(grep -c 'cruciblecli installer' "$_cli/home/.bashrc")" = "$1" ]; }
    still_mine() { grep -q 'keep this line' "$_cli/home/.bashrc"; }
    damaged() {
        printf '%064d  %s\n' 0 "$_cli_asset" > "$_cli/archive.tar.gz.sha256"
        cli_install
    }

    check     "it installs" cli_install
    check     "and cruciblecli runs from ~/.local/bin" cli_runs
    check     "the PATH is set for the next terminal" path_lines 1
    check     "installing again changes nothing" cli_install
    check     "and adds no second PATH line" path_lines 1
    check_not "a damaged download is refused" damaged
    check     "and what was installed still runs" cli_runs
    rm -f "${_cli:?}/archive.tar.gz.sha256"
    check     "it uninstalls" cli_install --uninstall
    check_not "cruciblecli is gone" test -e "$_cli/home/.local/bin/cruciblecli"
    check_not "and its folder" test -e "$_cli/home/.local/lib/crucible-cli"
    check     "the PATH line goes with it" path_lines 0
    check     "and the rest of the file stays" still_mine
    rm -rf "${_cli:?}"
fi

echo
echo "$((PASS + FAIL)) checks, $FAIL failed"
[ "$FAIL" -eq 0 ]
