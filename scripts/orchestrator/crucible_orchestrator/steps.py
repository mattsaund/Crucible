# SPDX-License-Identifier: MIT
"""What a loop needs to know about the steps it takes.

One prompt is worked in a loop: the expert acts, sees what came of it, and acts
again until the request is done. What is here keeps that loop honest about
itself: whether a call is one it has already made with nothing changed since,
whether it changes anything at all, what a RUN that only printed lines of a
file should have been, and what to tell a model whose reply nearly called a
tool and did not.
"""

import collections
import hashlib
import os
import re
import shlex


def clip(text, limit):
    """At most `limit` characters, cut at a word rather than through one."""
    text = text.strip()
    if len(text) <= limit:
        return text
    cut = text[:limit]
    # Between two words is a line break as much as a space: a thought that
    # lists files or code a line at a time can go far without a space, and was
    # cut through a word. A long run with no break at all, a path or some
    # JSON, is cut after its last slash or comma rather than inside a name.
    space = max(cut.rfind(" "), cut.rfind("\n"), cut.rfind("\t"))
    mark = max((m.end() for m in re.finditer(r"[^\w\s]+", cut)), default=-1)
    if space > limit // 2:
        cut = cut[:space]
    elif mark > limit // 2:
        cut = cut[:mark]
    elif space > 0:
        cut = cut[:space]
    return cut.rstrip(" ,.;:\n\t") + "..."


def line(text, limit):
    """`text` as one line of at most `limit` characters, for a step's summary:
    the transcript draws an action on a line, and a line break in it is a space
    there."""
    return clip(" ".join((text or "").split()), limit)


def nudge_for(parsed):
    """What to say to a reply that called nothing, from what it nearly did.

    "Did not try" is not "tried and got the syntax wrong": a model writing
    `WRITE /path "fixed it"` is failing on one character, and is told which.
    """
    attempted = parsed.get("attempted", "none")
    if attempted == "call":
        return ("That tool call could not be read, so nothing was run. Make the call again, "
                "complete and on its own.")
    if parsed.get("inline") and attempted and attempted != "none":
        # "Here it is. WRITE: style.css" and a fence: right, but a call starts
        # a line, and nothing before it on the line is read.
        return ("That was nearly right, but it cannot be run: %s has to start a line of "
                "its own, with nothing before it on that line, and what goes with it on "
                "the lines after. Send it again like that." % attempted.upper())
    if attempted == "write":
        return ("That was nearly right, but it cannot be run. WRITE needs a colon "
                "after it, and the new contents of the file go in a fenced block "
                "on the following lines -- never on the same line, and never as a "
                "description of the change. Exactly this shape:\n\n"
                "WRITE: path/to/file\n```\n<the complete new contents>\n```\n\n"
                "Try that again.")
    if attempted and attempted != "none":
        verb = attempted.upper()
        return ("That was nearly right, but it cannot be run: %s needs a colon "
                "after it, like `%s: ...`. Write it again with the colon."
                % (verb, verb))
    return ("Take one action now, using exactly one of the commands you "
            "were given, on a line of its own, with its colon.")


# --- the same call again -------------------------------------------------------
#
# A prompt does not run a call it has already made: the answer would be the
# one it already has, so the model is told that and to use it. The loop shows
# the model only its last few exchanges, so a call is a repeat while the
# earlier one's result is still among them and nothing has changed since: the
# same verb given the same thing, or the same lines of the same file however
# they were read. Asked to make a header blue without being told which file,
# gpt-oss read the page with `sed -n` and grepped it for color names until its
# rounds ran out.
#
# The first repeat is not run, and is answered with REPEAT_NUDGE. The next one
# has the loop answer from what it has. A change to a file starts the count
# again.

REPEAT_NUDGE = ("You already did exactly that, and its result is above: nothing has changed "
                "since. Use it, and take a different step. Another repeat ends this {}.")

# The same of the change it made last. Told only that nothing had changed since,
# Gemma 4 sent its edit a third time, and then answered that the bug was still there.
WENT_IN = ("That change is in {} already: you made it just now, and it was written. Do not send it "
           "again. If more of the request is left, do that now. If not, answer, and say what you changed.")

# Commands that only look. A RUN made of nothing else changes nothing, so what
# was seen before it still stands; after any other command, it is seen afresh.
LOOKING = frozenset(("cat", "nl", "head", "tail", "sed", "grep", "egrep", "fgrep", "rg", "ag",
                     "ls", "find", "wc", "tree", "file", "stat", "pwd", "which", "less", "more",
                     "du", "cut", "diff", "cd", "echo"))

# The verbs that only look, whatever they are given.
LOOKS = frozenset(("list", "read", "find", "search", "fetch"))

# The verbs whose answer is how things are at that moment, the screen or what a
# running program has printed, which asking again rightly changes.
MOMENTS = frozenset(("screenshot", "click", "move", "type", "key", "scroll", "start", "stop", "logs"))

# READ's own range, "big.py 120-180", and a sed script that prints lines by
# number: 120,180p, 120p or 120,$p.
READ_RANGE = re.compile(r"^(.*\S)\s+(\d{1,9})\s*-\s*(\d{1,9})$")
SED_LINES = re.compile(r"^(\d{1,9})(?:,(\d{1,9}|\$))?p$")

# How a shell says it has no such program: dash, bash, zsh and cmd.
NOT_FOUND = re.compile(r"(?:^|\n)[^\n:]*:\s*(?:(?:line )?\d+:\s*)?([\w.+-]+): (?:command )?not found"
                       r"|command not found: ([\w.+-]+)"
                       r"|'([^'\n]+)' is not recognized as an internal or external command")


def shell_words(command):
    """`command` in words, with each pipe, redirection and `&&` a word of its
    own; None when a shell could not read it either."""
    try:
        lexer = shlex.shlex(command, posix=True, punctuation_chars=True)
        lexer.whitespace_split = True
        return list(lexer)
    except ValueError:
        return None


def is_joint(word):
    """Whether a word is the shell's punctuation rather than a program's."""
    return bool(word) and set(word) <= set("();<>|&")


def project_path(path, root=""):
    """A file named the way the project's listing names it, relative to the root."""
    path = path.strip()
    # Windows writes a folder with either slash, and in any case.
    slashes = "/\\" if os.sep == "\\" else "/"
    base = root.rstrip(slashes)
    if base and os.path.normcase(path).startswith(os.path.normcase(base) + os.sep):
        path = path[len(base) + 1:]
    while path[:1] == "." and path[1:2] and path[1] in slashes:
        path = path[2:]
    return path


def printed_lines(words):
    """What one command of a pipeline prints of a file, as (file, first, last):
    a last of 0 is to the end, a first below 0 is that many lines from the end,
    and the file is None when the lines come down the pipe. None when the
    command does anything else."""
    program = os.path.basename(words[0]) if words else ""
    args = words[1:]
    if program in ("cat", "nl"):
        files = [a for a in args if not a.startswith("-")]
        return (files[0], 0, 0) if len(files) == 1 else None
    if program == "sed":
        if "-n" not in args or any(a.startswith("-i") or a.startswith("--in-place") for a in args):
            return None
        rest = [a for a in args if a not in ("-n", "-e")]
        lines = SED_LINES.match(rest[0]) if 1 <= len(rest) <= 2 else None
        if not lines:
            return None
        first = int(lines.group(1))
        last = first if lines.group(2) is None else 0 if lines.group(2) == "$" else int(lines.group(2))
        return (rest[1] if len(rest) == 2 else None), first, last
    if program in ("head", "tail"):
        count, files, wanted = "10", [], False
        for a in args:
            if wanted:
                count, wanted = a, False
            elif a in ("-n", "--lines"):
                wanted = True
            elif a.startswith("--lines="):
                count = a[len("--lines="):]
            elif re.fullmatch(r"-n\+?\d+|-\d+", a):
                count = a[2:] if a.startswith("-n") else a[1:]
            elif a.startswith("-"):
                return None   # bytes, following a growing file: not lines of it
            else:
                files.append(a)
        if len(files) > 1 or not re.fullmatch(r"\+?\d{1,9}", count):
            return None
        file = files[0] if files else None
        if program == "head":
            return (file, 1, int(count)) if not count.startswith("+") else None
        return (file, int(count[1:]), 0) if count.startswith("+") else (file, -int(count), 0)
    return None


def read_of(call, root=""):
    """The lines of a file a call does nothing but read, as (file, first, last):
    for READ, and for a RUN that prints them with sed -n, cat, nl, head or tail,
    alone or in a pipe. None for any other call."""
    kind = call.get("kind", "")
    argument = (call.get("argument") or "").strip()
    if kind == "read":
        ranged = READ_RANGE.match(argument)
        if ranged:
            return project_path(ranged.group(1), root), int(ranged.group(2)), int(ranged.group(3))
        return project_path(argument, root), 0, 0
    words = shell_words(argument) if kind == "run" else None
    if not words:
        return None
    stages = [[]]
    for word in words:
        if word == "|":
            stages.append([])
        elif is_joint(word):
            return None
        else:
            stages[-1].append(word)
    read = printed_lines(stages[0])
    if read is None or read[0] is None:
        return None
    for stage in stages[1:]:
        narrowed = printed_lines(stage)
        if narrowed is None or narrowed[0] is not None or read[1:] != (0, 0):
            return None
        read = (read[0],) + narrowed[1:]
    return (project_path(read[0], root),) + read[1:]


# What node says when the script it was given is written for a web page. A
# model takes it for a bug in what it just wrote, and LFM2.5 rewrote a working
# delete button five times trying to make it go away.
PAGE_ONLY = re.compile(r"ReferenceError: (?:document|window|localStorage|sessionStorage|navigator|alert|location) "
                       r"is not defined")
PAGE_ONLY_HINT = ("\n(That file runs in a web page, which node does not have, so this error says "
                  "nothing about your change. Read the file to check it.)")


def needs_a_page(call, result):
    """Whether a RUN failed only because node was given a script for a web page."""
    return (call.get("kind") == "run" and not result.get("ok")
            and bool(re.search(r"\bnode(?:js)?\b", call.get("argument") or ""))
            and bool(PAGE_ONLY.search(result.get("output") or "")))


# gpt-oss's own edit tool, which it runs as a command when it forgets this
# one has none. Told so in the result, with what to use instead: without it,
# it re-read the file it could not change until the repeat guard ended the task.
APPLY_PATCH = re.compile(r"\s*(?:cd\s+\S+\s*&&\s*)?apply_patch\b")
APPLY_PATCH_HINT = ("\n(There is no apply_patch here. Change part of a file with EDIT: <path> and "
                    "SEARCH/REPLACE blocks, or write it whole with WRITE: <path>.)")


def read_hint(call, result, root=""):
    """For a RUN that printed lines of a file in the project and did nothing
    else, a line to go after its result naming the READ that does the same and
    numbers them; for a RUN of apply_patch, which is not here, what to use
    instead; for node run on a web page's script, what that error means; ""
    otherwise."""
    if needs_a_page(call, result):
        return PAGE_ONLY_HINT
    if call.get("kind") == "run" and APPLY_PATCH.match(call.get("argument") or ""):
        return APPLY_PATCH_HINT
    read = read_of(call, root) if call.get("kind") == "run" and result.get("ok") else None
    if read is None or os.path.isabs(read[0]) or read[0].startswith(".."):
        return ""
    path, first, last = read
    if first > 0 and last >= first:
        return "\n(READ: %s %d-%d reads the same lines, numbered.)" % (path, first, last)
    return "\n(READ: %s reads it numbered, and READ: %s 1-80 just those lines.)" % (path, path)


def not_installed(call, result):
    """The program a RUN reached for that this machine does not have, or ""."""
    if call.get("kind") != "run" or result.get("ok"):
        return ""
    found = NOT_FOUND.search(result.get("output") or "")
    return next((name for name in found.groups() if name), "") if found else ""


def only_looks(call):
    """Whether a call changes nothing, so that what was seen before it stands."""
    kind = call.get("kind", "")
    if kind in LOOKS:
        return True
    words = shell_words(call.get("argument") or "") if kind == "run" else None
    if not words:
        return False
    command = []
    for word in words + [";"]:
        if not is_joint(word):
            command.append(word)
            continue
        if word not in ("|", "||", "&&", ";"):
            return False   # a redirection, a subshell, a program left running
        if command:
            program = os.path.basename(command[0])
            if (program not in LOOKING
                    or (program == "sed" and any(a.startswith("-i") for a in command[1:]))
                    or (program == "find" and any(a in ("-delete", "-exec", "-execdir", "-ok", "-okdir")
                                                  for a in command[1:]))):
                return False
        command = []
    return True


# What an edit puts in the place of the lines it takes out.
PUT_IN = re.compile(r"^={7}[ \t]*\n(.*?)^>{7}", re.M | re.S)


def puts_in(call):
    """All the text a WRITE or an EDIT puts into its file."""
    content = call.get("content") or ""
    return "".join(PUT_IN.findall(content)) if call.get("kind") == "edit" else content


def signature(call, root=""):
    """What makes two calls the same, or None for one that can rightly be made again."""
    kind = call.get("kind", "")
    if kind in MOMENTS:
        return None
    read = read_of(call, root)
    if read is not None:
        return ("read",) + read
    return (kind, (call.get("argument") or "").strip(), (call.get("content") or "").strip())


def spoken(call):
    """A call as the account of what was done names it: the verb, and what it
    was given."""
    return call.get("kind", "").upper() + ": " + line(call.get("argument") or "", 80)


class Repeats:
    """The calls one piece of work has made since anything last changed, each
    with where its result went among the exchanges the model is shown."""

    def __init__(self, root=""):
        self.root = root
        self.made = {}
        self.strikes = 0
        self.went_in = (None, "")   # the last call that changed a file, and the file

    def clear(self):
        """A new piece of work, with a window of its own: nothing in it is seen yet."""
        self.made = {}
        self.strikes = 0

    def again(self, call, shown_from):
        """Whether `call` was made already, with its result in what the model was
        just shown (its exchanges from `shown_from` on) and nothing changed
        since. Each one is a strike."""
        key = signature(call, self.root)
        at = self.made.get(key) if key is not None else None
        if at is None or at < shown_from:
            return False
        self.strikes += 1
        return True

    def nudge(self, call):
        """What `call` is told when it was made already."""
        made, changed = self.went_in
        return WENT_IN.format(changed) if made == signature(call, self.root) else REPEAT_NUDGE.format("request")

    def ran(self, call, result, at):
        """`call` was run, and its result is exchange `at`."""
        key = signature(call, self.root)
        if result.get("changed"):
            self.made = {}
            self.strikes = 0
            self.went_in = (key, result["changed"][0])
        elif not only_looks(call) and not not_installed(call, result):
            self.made = {}
        if key is not None:
            self.made[key] = at


# --- going in circles ------------------------------------------------------------
#
# A loop going in circles is not making progress, and a model that would notice
# that itself would not be going in circles, so the loop notices. Over a window
# rather than a counter: a 1.2B expert once alternated a LIST and a RUN that
# could not work, neither repeated consecutively, forever. If the last few
# actions came from a handful of distinct ones and none changed a file, it is
# cycling. "Changed nothing" keeps edit-test-edit-test, which is also two
# actions repeating, out of it: that is the sound of work being done.

CYCLE_WINDOW = 8     # actions looked at
CYCLE_DISTINCT = 3   # at most this many distinct ones


# --- the files a request names -----------------------------------------------------
#
# Asked for squares.py and then README.md, an expert made the first, described
# the second, and said all of it was done when it was asked. Whether a file is
# there is not a matter of opinion, so it is looked up and the expert is told.

FILE_KINDS = ("md|txt|rst|py|js|mjs|cjs|ts|tsx|jsx|html?|css|scss|json|ya?ml|toml|ini|cfg|csv|tsv|xml|svg|"
              "png|jpe?g|gif|webp|pdf|docx|xlsx|pptx|odt|sh|bat|ps1|c|h|cc|cpp|hpp|cs|java|kt|go|rs|rb|php|"
              "lua|sql|swift|tex|ipynb")
FILE_NAMED = re.compile(r"(?<![\w/.@:~$-])((?:[\w-]+/)*[\w-][\w.-]*\.(?:%s))(?![\w/-]|\.\w)" % FILE_KINDS,
                        re.IGNORECASE)
# Libraries and runtimes spelled the way a file is.
NOT_FILES = frozenset(("node.js", "next.js", "vue.js", "nuxt.js", "react.js", "express.js", "three.js",
                       "d3.js", "chart.js", "p5.js", "discord.js", "alpine.js", "ember.js", "backbone.js"))
# Folders with nothing in them that anybody asked for by name.
PASSED_BY = frozenset((".git", "node_modules", "__pycache__", ".venv", "venv"))
LOOKED_THROUGH = 20000    # files and folders, before it is given up as not known


def files_named(prompt):
    """The files `prompt` names, once each and in its order."""
    found = []
    for match in FILE_NAMED.finditer(prompt or ""):
        name = match.group(1)
        if name.lower() not in NOT_FILES and name not in found:
            found.append(name)
    return found


def look_for(root, names):
    """Where each of `names` is in the project, as {name: its path from the
    root}: at that path, or else the one file called that in any folder of it.
    "" where the project has no such file, and None where that cannot be told:
    there is more than one, or the project is too large to look all through."""
    if not root:
        return {name: None for name in names}
    found = {name: name if os.path.exists(os.path.join(root, name)) else "" for name in names}
    lost = {os.path.basename(name).lower() for name in names if not found[name]}
    if not lost:
        return found
    seen, there = 0, {}
    for folder, folders, files in os.walk(root):
        folders[:] = [f for f in folders if f not in PASSED_BY]
        seen += len(folders) + len(files)
        if seen > LOOKED_THROUGH:
            return {name: path or None for name, path in found.items()}
        for one in files:
            if one.lower() in lost:
                there.setdefault(one.lower(), []).append(os.path.relpath(os.path.join(folder, one), root))
    for name, path in found.items():
        paths = there.get(os.path.basename(name).lower(), []) if not path else []
        if paths:
            found[name] = paths[0].replace(os.sep, "/") if len(paths) == 1 else None
    return found


PICTURE = re.compile(r"\.(?:png|jpe?g|gif|webp|bmp|ico|tiff?)$", re.IGNORECASE)


def is_text(path):
    """Whether a file reads as text, by its name and how it starts."""
    if PICTURE.search(path):
        return False
    with open(path, "rb") as file:
        return b"\0" not in file.read(4096)


def not_there(root, names):
    """Which of `names` the project has no file for. None of them when that
    cannot be told."""
    return [name for name, path in look_for(root, names).items() if path == ""]


# --- a file replaced without a look at it -------------------------------------------
#
# WRITE replaces a file whole. An expert asked for a blue heading wrote a page
# of its own over the one that was there, form, table and all, having never
# opened it. So the first WRITE over a file nobody has looked at shows what is
# in it instead, and the next one goes through.

KNOWN_SHARE = 0.5    # of a file's lines in what replaces it: it was seen somewhere


EDIT_BLOCKS = re.compile(r"\s*(?:```.*\n\s*)?<{5,9} ?(?:SEARCH|HEAD|ORIGINAL|FIND)\b", re.IGNORECASE)


class Known:
    """The files one request has seen inside, by reading or by changing them."""

    def __init__(self, root=""):
        self.root = root
        self.files = set()

    def saw(self, path):
        self.files.add(os.path.normpath(project_path(path, self.root)))

    def ran(self, call, result):
        """`call` was run."""
        if not result.get("ok", True):
            return
        read = read_of(call, self.root)
        for path in ([read[0]] if read is not None else []) + list(result.get("changed") or []):
            self.saw(path)

    def unseen(self, call):
        """The file a WRITE would replace that this request has not looked at,
        or "". One most of whose lines are in what is to be written was seen
        somewhere, in what came with the prompt or an earlier one."""
        path = project_path(call.get("argument") or "", self.root)
        if call.get("kind") != "write" or not self.root or not path or os.path.normpath(path) in self.files:
            return ""
        if EDIT_BLOCKS.match(call.get("content") or ""):
            return ""   # an edit, whatever it is called, which goes in only where its lines are
        try:
            where = os.path.join(self.root, path)
            if not os.path.isfile(where):
                return ""
            if os.path.getsize(where) > STATE_BYTES:
                return path
            with open(where, encoding="utf-8", errors="replace") as file:
                there = [one.strip() for one in file if one.strip()]
        except (OSError, ValueError):
            return ""
        coming = {one.strip() for one in (call.get("content") or "").splitlines()}
        return path if sum(one in coming for one in there) < KNOWN_SHARE * len(there) else ""


def first_lines(text, lines, limit):
    """The first `lines` lines of `text`, or as many as `limit` characters
    hold, saying how many were left out."""
    said = text.rstrip().split("\n")
    kept, size = [], 0
    for one in said[:lines]:
        size += len(one) + 1
        if size > limit:
            break
        kept.append(one)
    left = len(said) - len(kept)
    return "\n".join(kept) + ("\n  (and %d more)" % left if left else "")


# --- undoing and redoing -----------------------------------------------------------
#
# The other way round and round: an edit, the edit that undoes it, and the first
# one again. Each changes a file, so it reads as progress, and a small expert
# once rewrote the same two lines sixty times until its actions ran out. What
# gives it away is where the file ends up: as it has been before in the same
# prompt, twice running. Once is an approach that was tried and taken back out,
# and what follows that is something new.

STATE_BYTES = 4 << 20    # the largest file looked at


class States:
    """What each file a prompt has changed has been since it began, and how many
    changes in a row have only put one back."""

    def __init__(self, root=""):
        self.root = root
        self.seen = {}
        self.back = 0

    def changed(self, paths):
        """`paths` were just changed. How many changes in a row, this one among
        them, have left every file they touched as it had already been."""
        if not paths:
            return 0
        been = True
        for path in paths:
            state = self.state(path)
            states = self.seen.setdefault(path, set())
            been = been and state is not None and state in states
            states.add(state)
        self.back = self.back + 1 if been else 0
        return self.back

    def state(self, path):
        """What is in the file now, as a mark to know it by. None when it cannot
        be read, or is too large to be read for this."""
        try:
            where = os.path.join(self.root, path)
            if os.path.getsize(where) > STATE_BYTES:
                return None
            with open(where, "rb") as file:
                return hashlib.sha1(file.read(), usedforsecurity=False).hexdigest()
        except (OSError, ValueError):
            return None


# --- the same thing failing, and the same lines rewritten ----------------------------
#
# Each try is a word or two off the last one, so it is not the same call again. An
# expert sent an edit with no ======= in it thirty-eight times, two seconds each, and
# said at the end that it had been made. Another wrote a line of a page, and wrote it
# again, and again, twenty-eight times. Both are told, and in the end stopped.
#
# How many changes a file has had says nothing by itself: thirty edits in thirty
# places are how a large file gets done. What goes round is a change that mostly takes
# out what the same request has only just put in, and puts in about as much again. A
# placeholder filled in with a page of code is not that.

FAILING_SAID = 3       # failures of one thing before it is told
FAILING_OVER = 6       # and before that is enough
REWRITING_EVERY = 5    # rewrites running, each time it is told
REWRITING_OVER = 10    # and before that is enough
OWN_SHARE = 0.5        # of what a rewrite takes out, how much the request had put in
GROWS = 3              # times what it took out, and it has gone further


def lines_in(path):
    """The lines of the file at `path`, and how many there are of each. Empty
    when there is no such file, and None when it cannot be told."""
    try:
        if not os.path.exists(path):
            return collections.Counter()
        if os.path.getsize(path) > STATE_BYTES:
            return None
        with open(path, encoding="utf-8", errors="replace") as file:
            return collections.Counter(one.strip() for one in file if one.strip())
    except (OSError, ValueError):
        return None


class Stuck:
    """How often what a call was at has failed since anything changed, and how
    many changes running have only gone over what the request itself wrote."""

    def __init__(self, root=""):
        self.root = root
        self.failures = {}
        self.file = ""        # the file being gone over
        self.rewrites = 0
        self.before = None    # the file about to be changed, and what is in it
        self.own = {}         # the lines this request has put in each file

    def handed_over(self):
        """Another expert has it, and has failed at none of this. A file gone
        over all this while is still being gone over."""
        self.failures = {}

    def failing(self, call, result):
        """`call` was run. How many times what it was at has failed now, or 0:
        it worked, or it names nothing to be at. Edits that did not go in are
        all one thing, whatever they name: one expert put a sentence where the
        file goes, another sentence each time, fifty-seven times."""
        kind, at = call.get("kind", ""), (call.get("argument") or "").strip()
        if kind in ("edit", "write"):
            kind, at = "change", "a file"
        if result.get("changed"):
            self.failures = {}
        key = (kind, at)
        if not at or result.get("ok", True):
            self.failures.pop(key, None)
            return 0
        self.failures[key] = self.failures.get(key, 0) + 1
        return self.failures[key]

    def about_to(self, call):
        """`call` is about to be run."""
        self.before = None
        if call.get("kind") in ("write", "edit") and self.root:
            path = os.path.normpath(project_path(call.get("argument") or "", self.root))
            self.before = (path, lines_in(os.path.join(self.root, path)))

    def rewriting(self, call, result):
        """`call` was run. How many changes running have gone over the same
        file's lines, all of them the request's own, or 0 when this one did
        something else. Looking at things, and failing to change one, is
        neither. Running something begins the count again: changing and trying
        is how work gets done."""
        changed = [os.path.normpath(path) for path in result.get("changed") or []]
        if not changed:
            if call.get("kind", "") not in ("edit", "write", "read", "find", "list"):
                self.rewrites = 0
            return 0
        path, was = self.before or ("", None)
        now = lines_in(os.path.join(self.root, path)) if changed == [path] and was is not None else None
        if now is None:
            self.rewrites = 0
            return 0
        out, new = was - now, now - was
        if not out and not new:
            return 0
        own = self.own.setdefault(path, collections.Counter())
        kept = sum((out & own).values())
        self.own[path] = own - out + new
        over = (out and kept >= OWN_SHARE * sum(out.values())
                and sum(new.values()) < GROWS * sum(out.values()))
        if not over:
            self.rewrites = 0
            return 0
        self.rewrites = self.rewrites + 1 if path == self.file else 1
        self.file = path
        return self.rewrites


class Cycles:
    """The last few actions, and whether they are going round."""

    def __init__(self, window=CYCLE_WINDOW, distinct=CYCLE_DISTINCT):
        self.window = window
        self.distinct = distinct
        self.seen = []

    def clear(self):
        self.seen = []

    def add(self, call, changed):
        """`call` was run, and `changed` says whether it changed a file. True
        once a full window is the same few actions changing nothing."""
        key = spoken(call) + "|" + (call.get("content") or "")
        self.seen = (self.seen + [(key, bool(changed))])[-self.window:]
        if len(self.seen) < self.window:
            return False
        return (not any(moved for _, moved in self.seen)
                and len({key for key, _ in self.seen}) <= self.distinct)
