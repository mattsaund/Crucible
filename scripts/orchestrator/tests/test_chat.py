# SPDX-License-Identifier: MIT
"""A chat turn against a core that plays the expert from a script.

The core here keeps a transcript the way the real one does -- a round's words
streamed onto the reply, a paragraph before them when the turn had said
something already, actions above it -- so what a turn leaves on screen can be
read back and checked, along with what the expert was sent each round.
tests/test_chat.cpp walks the same turns through the real core.
"""

import json
import ntpath
import posixpath
import os
import re
import sys
import tempfile
import types
import unittest
from unittest import mock

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))

from crucible_orchestrator import chat, rpc  # noqa: E402

ROSTER = [
    {"id": "programming", "name": "Programming", "tag": "PROG", "blurb": "code",
     "keywords": ["python"], "examples": []},
    {"id": "writing", "name": "Writing", "tag": "WRIT", "blurb": "docs",
     "keywords": ["readme"], "examples": []},
]

VERBS = ("LIST", "READ", "WRITE", "EDIT", "RUN", "NOTE", "DONE", "SEARCH", "SCREENSHOT", "HANDOFF")


def parse(answer):
    """A small stand-in for the core's parser: `VERB: argument`, a fence
    after WRITE, and a SEARCH line as a search."""
    match = re.search(r"^(%s): ?(.*)$" % "|".join(VERBS), answer, re.M)
    search = re.search(r"^SEARCH: ?(.*)$", answer, re.M)
    if match and match.group(1) in ("WRITE", "EDIT") and len(match.group(2).split()) > 5:
        if not re.match(r"\s*(```|<{5,9})", answer[match.end():]):
            match = None   # "EDIT: Made the heading of page.html blue, as asked."
    if not match:
        # A verb with no colon, a word after it or none: "DONE" on a line of its own.
        near = re.search(r"^(%s)(?: \S| *$)" % "|".join(VERBS), answer, re.M)
        inside = re.search(r"^.*\S (WRITE|EDIT): ?\S.*\n(```|<{5,9} ?SEARCH)", answer, re.M)
        if "<tool_call>" in answer:
            return {"call": None, "attempted": "call", "search": "", "prose": answer.split("<tool_call>")[0].strip()}
        if not near and inside:
            return {"call": None, "attempted": inside.group(1).lower(), "inline": True, "search": ""}
        return {"call": None, "attempted": near.group(1).lower() if near else "none", "search": ""}
    content = ""
    if match.group(1) == "WRITE":
        fence = re.search(r"```\n(.*?)```", answer, re.S)
        content = fence.group(1) if fence else ""
    if match.group(1) == "EDIT":
        content = answer[match.end():].strip()
    return {"call": {"kind": match.group(1).lower(), "argument": match.group(2).strip(),
                     "content": content, "shell": "", "unrun": ""},
            "attempted": "none", "search": search.group(1).strip() if search else ""}


def native(name, arguments):
    """A small stand-in for tools::call_from_native."""
    try:
        given = json.loads(arguments or "{}")
    except ValueError:
        return {"call": None, "error": "its arguments are not valid JSON", "attempted": "none", "search": ""}
    if name == "web_search":
        return {"call": None, "attempted": "none", "search": given["query"]}
    kinds = {"read_file": ("read", "path"), "write_file": ("write", "path"), "list_files": ("list", "path"),
             "run_command": ("run", "command"), "hand_off": ("handoff", "next_step")}
    if name not in kinds:
        return {"call": None, "error": "there is no tool called " + name, "attempted": "none", "search": ""}
    kind, field = kinds[name]
    if field not in given:
        return {"call": None, "error": name + " needs " + field, "attempted": "none", "search": ""}
    return {"call": {"kind": kind, "argument": given[field], "content": given.get("content", ""),
                     "shell": "", "unrun": ""}, "attempted": "none", "search": ""}


def calling(name, answer="", **arguments):
    """A round that called a tool in the model's own format."""
    return said(answer, output_tokens=5,
                calls=[{"id": "call_" + name, "name": name, "arguments": json.dumps(arguments)}])


def said(answer="", **extra):
    """One round's reply, as the script gives it."""
    out = {"answer": answer, "reasoning": "", "error": "", "discard": False, "notes": [],
           "canceled": False, "hit_limit": False, "output_tokens": max(1, len(answer) // 4)}
    out.update(extra)
    return out


class ScriptedCore:
    """The core, with the expert's rounds taken from a list."""

    def __init__(self, rounds, seat=None, has_model=True, cancel=False, auto_edits=False,
                 approve=True, used=100, size=1000, dropped=0, results=1, pictures="",
                 sees=True, older=0):
        self.rounds = list(rounds)
        self.seat = {"ok": True, "remote": False, "sees_images": True, "takes_effort": False,
                     "workshop": True, "tools": "\n\nTOOLS"}
        self.seat.update(seat or {})
        self.has_model = has_model
        self.cancel = cancel
        self.auto_edits = auto_edits
        self.approve = approve
        self.used = used
        self.size = size
        self.dropped = dropped
        self.older = older     # messages from before the prompt, which take what is used by twos
        self.results = results
        self.pictures = pictures
        self.sees = sees
        # What the turn has done, as the core would keep it.
        self.reply = ""
        self.actions = []
        self.ended = None
        self.calls = []        # every method, in order
        self.moods = []
        self.sent = []         # the turn's own messages, each round
        self.systems = []      # each round's own instructions, or None for the turn's
        self.paragraphs = []   # whether each round began with a paragraph
        self.ran = []
        self.asked_edit = []
        self.searched = []
        self.routed = None
        self.routes = []       # every expert seated, in order
        self.loads = 0
        self.for_work = []     # whether each load was for work
        self.opens = 0
        self.quiet = []        # the checkpoint rounds' messages, never shown
        self.notes = []        # the account each round was given beside the request
        self.offered = []      # whether each round was offered its tools
        self.opened = None
        self.fitted = None
        self.replies_during_asks = []
        self.refuse = {}       # what an expert's load says, by id, for one that fails
        self.round_params = [] # everything each round was asked with

    def call(self, method, params=None):
        params = params or {}
        self.calls.append(method)
        if method.startswith("turn."):
            assert params.get("turn") == 3, method + " did not name the turn"
        if method == "delegator.ready":
            return {"available": False}
        if method == "delegator.done":
            return {}
        if method == "engine.flags":
            return {"stop": False, "cancel": self.cancel, "running": True, "auto_edits": self.auto_edits}
        if method == "mood":
            self.moods.append((params["mood"], params["text"]))
            return {}
        if method == "turn.route":
            self.routed = params["decision"]
            self.routes.append(params["decision"]["expert"])
            return {"has_model": self.has_model}
        if method == "turn.load":
            self.loads += 1
            self.for_work.append(params["work"])
            refused = self.refuse.get(self.routed["expert"]) if self.routed else None
            if refused:
                return {"ok": False, "error": refused}
            return dict(self.seat)
        if method == "turn.open":
            self.opened = params
            self.opens += 1
            return {"used": self.used, "size": self.size, "older": self.older}
        if method == "turn.fit":
            self.fitted = params
            dropped = self.dropped
            budget = params["budget"] if "budget" in params else self.used - params["free"]
            while self.older >= 2 and self.used > budget and params["policy"] != "stop":
                self.used -= 200
                self.older -= 2
                dropped += 2
            return {"dropped": dropped, "used": self.used}
        if method == "turn.round":
            self.round_params.append(dict(params))
            if params.get("quiet"):
                # The checkpoint's round: what it says never reaches the reply.
                self.quiet.append([dict(m) for m in params["messages"]])
                out = self.rounds.pop(0) if self.rounds else said("(out of script)")
                return dict(out, reply=self.reply)
            self.sent.append([dict(m) for m in params["messages"]])
            self.systems.append(params.get("system"))
            self.notes.append(params.get("note", ""))
            self.offered.append(params.get("tools", True))
            self.paragraphs.append(params["paragraph"])
            out = self.rounds.pop(0) if self.rounds else said("(out of script)")
            if out.get("looped"):
                # Streamed and then stopped: the turn takes it off again.
                self.reply += ("\n\n" if params["paragraph"] else "") + out["answer"]
                return dict(out, reply=self.reply)
            if out["answer"] and not out.get("discard"):
                if params["paragraph"]:
                    self.reply += "\n\n"
                self.reply += out["answer"]
            out = dict(out)
            out["reply"] = self.reply
            return out
        if method == "tools.parse":
            return parse(params["answer"] or params["reasoning"])
        if method == "tools.native":
            return native(params["name"], params["arguments"])
        if method == "turn.ask_edit":
            self.asked_edit.append(params["call"]["argument"])
            self.reply = params["reply"]
            self.replies_during_asks.append(self.reply)
            return {"approved": self.approve}
        if method == "turn.tool":
            call = params["call"]
            self.ran.append((call["kind"], call["argument"]))
            return {"ok": True, "output": "ran " + call["kind"] + " " + call["argument"],
                    "summary": call["kind"] + " " + call["argument"], "detail": "the diff",
                    "changed": [], "picture": "", "pictures": self.pictures, "sees": self.sees}
        if method == "turn.search":
            self.searched.append(params["query"])
            if not self.results:
                return {"count": 0, "error": 'nothing found for "%s"' % params["query"],
                        "provider": "searxng", "text": "nothing for " + params["query"]}
            return {"count": self.results, "error": "", "provider": "searxng",
                    "text": "results for " + params["query"]}
        if method in ("turn.show", "turn.end"):
            self.actions.extend(a["summary"] for a in params.get("actions", []))
            if "reply" in params:
                self.reply = params["reply"]
            if method == "turn.end":
                self.ended = params
            return {}
        raise AssertionError("unexpected call " + method)


class InAFolder(ScriptedCore):
    """The core at work in a real folder: LIST, READ and WRITE do what they say."""

    def __init__(self, root, rounds, **extra):
        super().__init__(rounds, **dict({"auto_edits": True}, **extra))
        self.root = root

    def call(self, method, params=None):
        out = super().call(method, params)
        if method != "turn.tool":
            return out
        kind, name = params["call"]["kind"], params["call"]["argument"]
        where = os.path.join(self.root, name)
        if kind == "list":
            names = sorted(os.listdir(where))
            return dict(out, output=name + ":\n" + ("".join("  %s\n" % one for one in names) or "  (empty)\n"))
        if kind == "read":
            with open(where) as file:
                return dict(out, output=file.read())
        if kind == "write":
            os.makedirs(os.path.dirname(where) or ".", exist_ok=True)
            with open(where, "w") as file:
                file.write(params["call"]["content"])
            return dict(out, changed=[name])
        return out


class Coming(ScriptedCore):
    """The core with what each kind of action comes back with given to it."""

    def __init__(self, rounds, back):
        super().__init__(rounds, auto_edits=True)
        self.back = back

    def call(self, method, params=None):
        out = super().call(method, params)
        return dict(out, **self.back.get(params["call"]["kind"], {})) if method == "turn.tool" else out


def saying_what_changed(core):
    """`core`, with a write or an edit saying which file it changed, as the real one does."""
    original = core.call

    def call(method, params=None):
        out = original(method, params)
        if method == "turn.tool" and params["call"]["kind"] in ("write", "edit"):
            out = dict(out, changed=[params["call"]["argument"]])
        return out
    core.call = call
    return core


def params(**extra):
    out = {"turn": 3, "prompt": "What is in notes.txt?", "pinned": "", "attachments": [],
           "roster": ROSTER,
           "seats": {"programming": {"model": True}, "writing": {"model": True}},
           "routing": {}, "system_prompt": "You are helpful.", "effort": "", "web_search": False,
           "search_rounds": 2, "search_tools": "\n\nSEARCH TOOLS", "overflow": "rolling"}
    out.update(extra)
    return out


def run(core, **extra):
    chat.turn(core, params(**extra))
    return core


class ASeatThatWillNotLoad(unittest.TestCase):
    TOO_BIG = "flint.gguf would put 12.3 GB on an RTX 3060, which has 11.5 GB free"

    def core(self, *rounds):
        core = ScriptedCore(list(rounds) or [said("Done.")])
        return core

    def test_the_next_expert_takes_the_prompt_and_the_transcript_says_why(self):
        core = self.core(said("Answered by the other one."))
        core.refuse = {"programming": self.TOO_BIG}
        run(core, prompt="write some python")
        self.assertEqual(core.routes, ["programming", "writing"])
        self.assertEqual(core.loads, 2)
        self.assertEqual(core.ended["state"], "finished")
        self.assertEqual(core.reply, "Answered by the other one.")
        self.assertIn("Programming could not load, so Writing takes this", core.actions)

    def test_with_nobody_left_the_turn_fails_with_the_first_experts_reason(self):
        core = self.core()
        core.refuse = {"programming": self.TOO_BIG, "writing": "writing.gguf is not there"}
        run(core, prompt="write some python")
        self.assertEqual(core.ended["state"], "failed")
        self.assertEqual(core.ended["reason"], self.TOO_BIG)

    def test_a_prompt_sent_to_an_expert_by_name_stays_with_it(self):
        core = self.core()
        core.refuse = {"programming": self.TOO_BIG}
        run(core, pinned="programming")
        self.assertEqual(core.routes, ["programming"])
        self.assertEqual(core.ended["state"], "failed")
        self.assertEqual(core.ended["reason"], self.TOO_BIG)

    def test_a_load_the_person_stopped_is_not_passed_to_anybody(self):
        core = self.core()
        core.refuse = {"programming": "stopped"}
        run(core, prompt="write some python")
        self.assertEqual(core.routes, ["programming"])
        self.assertEqual(core.ended["state"], "canceled")


class TheCheckBeforeItEnds(unittest.TestCase):
    """A prompt that wants something made or changed is asked once more if it is finished."""

    def test_what_counts_as_asking_for_work(self):
        for prompt in ("Make the page heading blue and center it.",
                       "Add a monthly summary page, then write a short note in README.md.",
                       "The Net total is wrong. Find out why and fix it.",
                       "Can you add a delete button?",
                       "please rename app.js"):
            self.assertTrue(chat.asks_for_work(prompt), prompt)
        for prompt in ("What does byMonth in app.js return?",
                       "How do I add a button in HTML?",
                       "Explain how to fix a merge conflict.",
                       "why did the build fail",
                       "Thanks!", "", None):
            self.assertFalse(chat.asks_for_work(prompt), prompt)

    def test_a_question_is_answered_with_no_check(self):
        core = run(ScriptedCore([said("It says hello.")]))
        self.assertEqual(core.quiet, [])
        self.assertEqual(core.reply, "It says hello.")

    def test_work_that_is_done_says_so_and_the_answer_stands(self):
        checked = run(ScriptedCore([said("WRITE: a.txt\n```\nx\n```"), said("Made a.txt."),
                                    said("All requirements have been met. DONE")], auto_edits=True))
        self.assertEqual(checked.reply, "Made a.txt.")
        core = run(ScriptedCore([said("WRITE: a.txt\n```\nx\n```"), said("Made a.txt."), said("DONE")],
                                auto_edits=True), prompt="Make a.txt")
        self.assertEqual(len(core.quiet), 1)
        self.assertIn(chat.REVIEW.format("Make a.txt"), core.quiet[0][-1]["content"])
        self.assertEqual(core.reply, "Made a.txt.")
        self.assertEqual(core.ended["state"], "finished")
        self.assertTrue(core.ended["remember"])

    def test_the_word_the_check_asks_for_stays_out_of_the_answer(self):
        core = run(ScriptedCore([said("WRITE: a.txt\n```\nx\n```"), said("Made a.txt."),
                                 said("WRITE: b.txt\n```\ny\n```"),
                                 said("Made both files. All requirements have been met. DONE")],
                                auto_edits=True), prompt="Make a.txt and b.txt")
        self.assertEqual(core.reply, "Made both files. All requirements have been met.")
        for kept in ("Its status is now DONE", "Set the flag to DONE."):
            self.assertEqual(chat.TRAILING_DONE.sub("", kept), kept)

    WROTE = said("WRITE: a.txt\n```\nx\n```")

    def checked(self, *rounds, back=None, prompt="Make a.txt", **extra):
        """A prompt that wrote a.txt and said so, then `rounds` from its check on."""
        back = dict({"write": {"ok": True, "changed": ["a.txt"]}}, **(back or {}))
        return run(Coming([self.WROTE, said("Made a.txt, with an x in it."), *rounds], back), prompt=prompt, **extra)

    def test_looking_once_more_leaves_the_answer_where_it_is(self):
        # gpt-oss reads its file again and says DONE. Its answer was taken off
        # for that look, and half its prompts ended "stopped without answering".
        for look in ("READ: a.txt", "LIST: .", "RUN: cat a.txt | head -3", "SCREENSHOT: a.html"):
            for word in ("DONE", "DONE:", "**DONE**", "DONE: \u2705", "DONE: All requested changes have been applied.",
                         "All requirements have been met. DONE"):
                core = self.checked(said(look), said(word))
                self.assertEqual(core.reply, "Made a.txt, with an x in it.", (look, word))
                self.assertEqual(core.ended["state"], "finished")
                self.assertTrue(core.ended["remember"])
                self.assertNotIn("reply", core.ended)   # nothing said in its place
                self.assertEqual(len(core.ran), 2)
                # Both of the check's rounds are out of sight, and none is
                # spent on asking for the word with a colon after it.
                self.assertEqual((len(core.sent), len(core.quiet)), (2, 2), (look, word))
                self.assertEqual(core.rounds, [])

    def test_the_word_written_into_the_file_it_made_is_only_the_word(self):
        # LFM2.5 1.2B, asked to say DONE, put it where the file's one line was.
        edit = "EDIT: a.txt\n<<<<<<< SEARCH\nx\n=======\n%s\n>>>>>>> REPLACE"
        for call in (edit % "DONE", edit % "Done.", "WRITE: a.txt\n```\nDONE\n```"):
            core = self.checked(said(call))
            self.assertEqual(core.reply, "Made a.txt, with an x in it.", call)
            self.assertEqual(len(core.ran), 1, call)   # the file it made, and nothing since
            self.assertEqual(core.ended["state"], "finished")
        # And after the check found something to do.
        core = self.checked(said("WRITE: b.txt\n```\ny\n```"), said(edit % "DONE"))
        self.assertEqual(len(core.ran), 2)
        # Not where the request is about the word, or there is more to the edit.
        core = self.checked(said(edit % "DONE"), said("Set it."), said("DONE"), prompt="Change the state in a.txt to done")
        self.assertEqual(len(core.ran), 2)
        core = self.checked(said(edit % "x is DONE"), said("Changed it."), said("DONE"))
        self.assertEqual(len(core.ran), 2)

    def test_what_is_said_beside_that_look_is_said_to_the_check(self):
        core = self.checked(said("Let me verify that it is there.\nREAD: a.txt"), said("DONE"))
        self.assertEqual(core.reply, "Made a.txt, with an x in it.")

    def test_put_afresh_after_a_look_it_is_the_answer(self):
        core = self.checked(said("READ: a.txt"), said("I made a.txt, and it holds a single line with an x."))
        self.assertEqual(core.reply, "I made a.txt, and it holds a single line with an x.")
        # But not when it says less than was there, nor when nobody looked.
        self.assertEqual(self.checked(said("READ: a.txt"), said("It is all there.")).reply,
                         "Made a.txt, with an x in it.")
        self.assertEqual(self.checked(said("All of the work that was asked for has been done now.")).reply,
                         "Made a.txt, with an x in it.")

    def test_a_check_that_goes_round_ends_on_the_answer(self):
        look = said("READ: a.txt")
        core = self.checked(look, look, look, said("(not asked)"))
        self.assertEqual(core.reply, "Made a.txt, with an x in it.")
        self.assertEqual(len(core.rounds), 1)

    def test_done_after_a_command_brings_the_answer_back(self):
        # A test run is more to do, and off the answer came for it. Nothing it
        # says has changed since, though.
        core = self.checked(said("RUN: python a.py"), said("DONE"))
        self.assertEqual(core.ran, [("write", "a.txt"), ("run", "python a.py")])
        self.assertEqual(core.reply, "Made a.txt, with an x in it.")
        self.assertEqual(core.rounds, [])

    def test_done_after_a_change_is_asked_what_was_done(self):
        more = said("WRITE: b.txt\n```\ny\n```")
        core = self.checked(more, said("DONE"), said("Made a.txt and b.txt."), said("(not checked again)"))
        self.assertEqual(core.sent[-1][-1]["content"], chat.SAID_ONLY_DONE)
        self.assertEqual(core.reply, "Made a.txt and b.txt.")
        self.assertEqual(len(core.rounds), 1)
        # Asked once. Then the answer it had is better than none.
        core = self.checked(more, said("DONE"), said("DONE"))
        self.assertEqual(core.reply, "Made a.txt, with an x in it.")
        self.assertTrue(core.ended["remember"])

    def test_done_and_nothing_else_is_asked_for_words(self):
        back = {"write": {"ok": True, "changed": ["a.txt"]}}
        core = run(Coming([self.WROTE, said("DONE"), said("Made a.txt."), said("DONE")], back), prompt="Make a.txt")
        self.assertEqual(core.sent[2][-1]["content"], chat.SAID_ONLY_DONE)
        self.assertEqual(len(core.quiet), 1)   # and what it says is checked as any answer is
        self.assertEqual(core.reply, "Made a.txt.")
        # What it will not say in words is said in the fewest.
        core = run(Coming([self.WROTE, said("DONE"), said("DONE")], back), prompt="Make a.txt")
        self.assertEqual(core.reply, "Done.")
        self.assertTrue(core.ended["remember"])
        self.assertNotIn("reply", core.ended)

    def test_an_answer_labeled_done_is_checked_like_any_other(self):
        core = run(ScriptedCore([said("LIST: ."), said("DONE: I made the page."), said("DONE")]), prompt="Make a page")
        self.assertEqual(core.reply, "I made the page.")
        self.assertIn("have not written", core.quiet[0][-1]["content"])

    def test_a_done_that_is_part_of_the_answer_is_left_alone(self):
        for answer in ("It prints:\nDONE", "DONE is the state of the last card."):
            core = run(ScriptedCore([said("READ: a.sh"), said(answer)]), prompt="What does a.sh print?")
            self.assertEqual(core.reply, answer)
            self.assertEqual(core.rounds, [])

    def test_stopping_the_check_keeps_the_answer(self):
        core = self.checked(said("", canceled=True))
        self.assertEqual(core.reply, "Made a.txt, with an x in it.")
        self.assertEqual(core.ended["status"], "")
        self.assertTrue(core.ended["remember"])
        # Stopped while it does more, it is stopped, with its answer put back.
        core = self.checked(said("RUN: make"), said("", canceled=True))
        self.assertEqual(core.reply, "Made a.txt, with an x in it.")
        self.assertEqual(core.ended["status"], "canceled")
        self.assertFalse(core.ended["remember"])

    def test_a_check_that_could_not_be_made_is_no_failure(self):
        core = self.checked(said("", error="rate limited", discard=True))
        self.assertEqual(core.reply, "Made a.txt, with an x in it.")
        self.assertEqual(core.ended["state"], "finished")
        self.assertIn("not checked: rate limited", core.actions)
        core = self.checked(said("", too_long=9000))
        self.assertEqual((core.ended["state"], core.reply), ("finished", "Made a.txt, with an x in it."))

    def test_an_answer_too_short_to_be_what_was_asked_for_is_asked_for_again(self):
        core = run(ScriptedCore([said("Sure, here it comes."), said("Leaves let go of the tree, one by one.")]),
                   prompt="Write a haiku")
        self.assertEqual(core.quiet[0][-1]["content"], chat.REVIEW_WORDS.format("Write a haiku"))
        self.assertEqual(core.reply, "Leaves let go of the tree, one by one.")
        # One that is short because that was asked for is the answer.
        core = run(ScriptedCore([said("Shine on."), said("DONE")]), prompt="Write a slogan")
        self.assertEqual(core.reply, "Shine on.")

    def test_a_change_only_described_is_made_when_it_is_checked(self):
        core = run(saying_what_changed(ScriptedCore([said("Change it like this:\n```\nh1 { color: blue }\n```"),
                                                     said("WRITE: style.css\n```\nh1 { color: blue }\n```"),
                                                     said("It is blue now."), said("DONE")], auto_edits=True)),
                   prompt="Make the heading blue")
        self.assertEqual(core.ran, [("write", "style.css")])
        self.assertEqual(len(core.quiet), 2)
        self.assertIn("It is blue now.", core.reply)

    def test_a_file_the_request_names_and_nobody_wrote_is_said_to_be_missing(self):
        with tempfile.TemporaryDirectory() as root:
            # It says it wrote both, and only wrote one, in a folder of its own.
            core = run(InAFolder(root, [said("WRITE: src/squares.py\n```\nx\n```"),
                                        said("I wrote squares.py and README.md."),
                                        said("WRITE: README.md\n```\nIt prints squares.\n```"),
                                        said("Both are written."), said("DONE")]),
                       prompt="Write squares.py, then README.md about it.", root=root)
            told = core.quiet[0][-1]["content"]
            self.assertIn(chat.NOT_THERE.format("it", "README.md"), told)
            self.assertNotIn("squares.py, README.md", told.split("Not in the project yet")[1])
            self.assertEqual(core.ran, [("list", "."), ("write", "src/squares.py"), ("write", "README.md")])
            # Checked again after that, with nothing missing now.
            self.assertNotIn("Not in the project yet", core.quiet[1][-1]["content"])
            self.assertEqual(core.reply, "Both are written.")

    def test_a_prompt_that_asks_for_work_opens_with_what_is_in_the_folder(self):
        with tempfile.TemporaryDirectory() as root:
            run_in = lambda rounds, **extra: run(InAFolder(root, rounds), root=root, **extra)
            # Nothing there: said where the tools are, and not a second time.
            self.assertEqual(len(run_in([said("Made it."), said("DONE")], prompt="Make a page").sent[0]), 0)
            for name in ("style.css", "app.js"):
                with open(os.path.join(root, name), "w") as file:
                    file.write("x\n")
            core = run_in([said("Made it."), said("DONE")], prompt="Make the heading blue")
            self.assertEqual(core.sent[0], [{"role": "assistant", "content": "LIST: ."},
                                            {"role": "user", "content": ".:\n  app.js\n  style.css"}])
            # Not something the expert did, so not in what it is seen to do.
            self.assertEqual(core.actions, [])
            # A question gets the answer it asked for, and the list if it asks.
            self.assertEqual(run_in([said("It is x.")], prompt="What is this project?").sent[0], [])
            # In the model's own format where it has one.
            own = run(InAFolder(root, [said("Made it."), said("DONE")], seat={"native": True}), root=root,
                      prompt="Make the heading blue")
            self.assertEqual(own.sent[0][0]["tool_calls"][0]["function"]["name"], "list_files")
            self.assertEqual(own.sent[0][1]["tool_call_id"], own.sent[0][0]["tool_calls"][0]["id"])

    def test_a_file_the_prompt_names_is_read_before_it_is_asked_about(self):
        with tempfile.TemporaryDirectory() as root:
            os.makedirs(os.path.join(root, "src"))
            for name, text in (("src/app.js", "return 1\n"), ("big.js", "x" * (chat.LOOK_BYTES + 1)),
                               ("a.pdf", "%PDF\0\0"), ("b.txt", "b"), ("c.txt", "c"), ("d.txt", "d")):
                with open(os.path.join(root, name), "w") as file:
                    file.write(text)
            ask = lambda prompt, **extra: run(InAFolder(root, [said("It returns 1.")], **extra), root=root,
                                              prompt=prompt)
            core = ask("What does app.js return?")
            self.assertEqual(core.sent[0], [{"role": "assistant", "content": "READ: src/app.js"},
                                            {"role": "user", "content": "return 1\n"}])
            self.assertEqual(core.actions, ["read src/app.js"])
            own = ask("What does app.js return?", seat={"native": True})
            self.assertEqual(own.sent[0][0]["tool_calls"][0]["function"],
                             {"name": "read_file", "arguments": '{"path": "src/app.js"}'})
            # Left to the expert: one too large to read whole, one that is no
            # text, one that is not there, and all past the second.
            for prompt in ("What is in big.js?", "What is in a.pdf?", "What is in gone.txt?"):
                self.assertEqual(ask(prompt).sent[0], [], prompt)
            self.assertEqual(ask("Compare b.txt, c.txt and d.txt").actions, ["read b.txt", "read c.txt"])
            # And one that would fill much of a small context.
            with open(os.path.join(root, "some.js"), "w") as file:
                file.write("x" * 1000)
            self.assertEqual([len(ask("What is in some.js?", size=size).sent[0]) for size in (2000, 4000, 0)],
                             [0, 2, 2])

    def test_a_long_folder_is_cut_and_says_how_much_was_left_out(self):
        first = chat.steps.first_lines
        self.assertEqual(first("a\nb\nc\n", 5, 100), "a\nb\nc")
        self.assertEqual(first("a\nb\nc\n", 2, 100), "a\nb\n  (and 1 more)")
        self.assertEqual(first("aaaa\nbbbb\ncccc", 9, 10), "aaaa\nbbbb\n  (and 1 more)")

    def test_a_file_nobody_looked_at_is_shown_before_it_is_replaced(self):
        with tempfile.TemporaryDirectory() as root:
            page = "<h1>Budget</h1>\n<form></form>\n<table></table>\n"
            where = os.path.join(root, "index.html")
            with open(where, "w") as file:
                file.write(page)
            blind = said("WRITE: index.html\n```\n<h1 style='color: blue'>Hi</h1>\n```")
            core = run(InAFolder(root, [blind, said("EDIT: index.html\n<<<<<<< SEARCH\nx\n=======\ny\n>>>>>>> REPLACE"),
                                        said("It is blue."), said("DONE")]),
                       prompt="Make the heading blue", root=root)
            self.assertEqual(core.ran, [("list", "."), ("read", "index.html"), ("edit", "index.html")])
            self.assertEqual(core.sent[1][-1]["content"], chat.NOT_LOOKED.format("index.html", page))
            with open(where) as file:
                self.assertEqual(file.read(), page)
            # Meant all the same, it is written when it is sent again.
            core = run(InAFolder(root, [blind, blind, said("It is blue."), said("DONE")]),
                       prompt="Make the heading blue", root=root)
            self.assertEqual(core.ran, [("list", "."), ("read", "index.html"), ("write", "index.html")])

    def test_the_same_edit_failing_over_and_over_is_told_and_then_stopped(self):
        # A word different every time, so none of them is the same call again,
        # and now and then not even a file.
        tries = [said("EDIT: %s\n<<<<<<< SEARCH\nold %d" % ("Made page.html blue" if n % 2 else "page.html", n))
                 for n in range(12)]
        bad = {"ok": False, "summary": "a SEARCH block has no ======= line after it", "output": "error: that"}
        core = run(Coming(tries[:chat.steps.FAILING_OVER] + [said("It could not be changed.")], {"edit": bad}),
                   prompt="Make it blue")
        self.assertEqual(len(core.ran), chat.steps.FAILING_OVER)
        self.assertNotIn("in a row", core.sent[2][-1]["content"])
        self.assertIn(chat.EDITS_FAIL.format(3), core.sent[3][-1]["content"])
        self.assertIn(chat.EDITS_FAILED_ENOUGH.format(6), core.sent[6][-1]["content"])
        self.assertEqual(core.reply, "It could not be changed.")

        # Anything else is counted by what it was at, and told by its name.
        no = {"ok": False, "summary": "exit 2", "output": "error: exit 2"}
        core = run(Coming([said("RUN: " + ("make" if n % 2 == 0 else "npm test")) for n in range(5)] +
                          [said("It does not build.")], {"run": no}))
        self.assertNotIn(" times now", core.sent[4][-1]["content"])
        self.assertIn(chat.FAILS.format("RUN: make", 3), core.sent[5][-1]["content"])

    def test_no_file_changed_is_said_before_the_prompt_ends(self):
        bad = {"ok": False, "summary": "no such lines", "output": "error: no such lines"}
        core = run(Coming([said("EDIT: page.html\n<<<<<<< SEARCH\nx"), said("I made it."),
                           said("It is made, truly."), said("DONE")], {"edit": bad}), prompt="Make it blue")
        self.assertIn(chat.NOTHING_CHANGED.format(chat.EVERY_ONE_FAILED), core.quiet[-1][-1]["content"])
        # Not when one of them went in after all.
        core = run(Coming([said("EDIT: page.html\n<<<<<<< SEARCH\nx"), said("WRITE: page.html\n```\ny\n```"),
                           said("It is made."), said("DONE")],
                          {"edit": bad, "write": {"ok": True, "changed": ["page.html"]}}), prompt="Make it blue")
        self.assertNotIn("have not written", core.quiet[-1][-1]["content"])
        # And when it only looked. "All files have been modified accordingly",
        # said an expert that had read one.
        core = run(Coming([said("READ: page.html"), said("It is blue now."), said("DONE")], {}), prompt="Make it blue")
        self.assertIn(chat.NOTHING_CHANGED.format(""), core.quiet[-1][-1]["content"])
        # A command may have changed files itself, and a poem needs none.
        core = run(Coming([said("RUN: sed -i s/red/blue/ page.html"), said("It is blue now."), said("DONE")], {}),
                   prompt="Make it blue")
        self.assertNotIn("have not written", core.quiet[-1][-1]["content"])
        core = run(Coming([said("Red."), said("DONE")], {}), prompt="Write a poem")
        self.assertNotIn("have not written", core.quiet[-1][-1]["content"])

    def test_an_answer_that_is_what_was_asked_for_is_not_checked(self):
        for prompt in ("Write a 1300 word guide to budgets with two code examples", "Write me a haiku about leaves",
                       "Create a table of the planets and their moons", "Write a function that reverses a string",
                       "Generate a list of ten names for a bakery"):
            self.assertTrue(chat.asks_for_words(prompt), prompt)
            core = run(ScriptedCore([said("Here it is, all eleven of the words that were asked for.")]), prompt=prompt)
            self.assertEqual(core.quiet, [], prompt)
        for prompt in ("Write a short note in README.md explaining it", "Make a small tip calculator web page",
                       "Write a poem and save it", "Add a function that reverses a string", "Fix the list",
                       "Write a story in story.txt", "Make the table wider", "Make our big blue title bold",
                       "What makes a good poem?"):
            self.assertFalse(chat.asks_for_words(prompt), prompt)
        # One that did something on the way is, and so is a promise of it.
        core = run(Coming([said("WRITE: haiku.txt\n```\nleaves\n```"), said("I wrote it down in a file for you, here."),
                           said("DONE")], {"write": {"ok": True, "changed": ["haiku.txt"]}}), prompt="Write a haiku")
        self.assertEqual(len(core.quiet), 1)
        core = run(ScriptedCore([said("Sure, here it comes."), said("Leaves fall.")]), prompt="Write a haiku")
        self.assertEqual(len(core.quiet), 1)

    def test_the_word_the_check_asks_for_is_no_label_on_the_answer(self):
        for said_last, shown in (("**DONE:** The page is there.", "The page is there."),
                                 ("DONE. The page is there.", "The page is there."),
                                 ("**DONE**\n\nThe page is there.", "The page is there.")):
            core = run(Coming([said("I will make the page."), said("WRITE: a.html\n```\n<p>hi</p>\n```"),
                               said(said_last), said("DONE")],
                              {"write": {"ok": True, "changed": ["a.html"]}}), prompt="Make a page that says hi")
            self.assertEqual(core.reply, shown)
        for as_it_was in ("DONE is the state of the last card now.", "DONE-ness is measured in cards.", "DONE"):
            self.assertEqual(chat.LEADING_DONE.sub("", as_it_was), as_it_was)

    def test_an_edit_reported_as_a_call_is_the_answer(self):
        write = said("WRITE: page.html\n```\ny\n```")
        core = run(Coming([write, said("EDIT: Made the heading of page.html blue, as asked."), said("DONE")],
                          {"write": {"ok": True, "changed": ["page.html"]}}), prompt="Make it blue")
        self.assertEqual(core.ran, [("write", "page.html")])
        self.assertEqual(core.reply, "Made the heading of page.html blue, as asked.")
        self.assertNotIn("have not written", core.quiet[-1][-1]["content"])
        # Reported with nothing written, or shown under its name, it is told so.
        for claim in ("EDIT: Made the heading of page.html blue, as asked.",
                      "Here is the page:\n\n**page.html**\n```html\n<h1>Hi</h1>\n```\nIt is in the project."):
            core = run(ScriptedCore([said(claim), said("It was not made.")], auto_edits=True), prompt="Make it blue")
            self.assertIn(chat.NOTHING_CHANGED.format(""), core.quiet[-1][-1]["content"])
        # Said in answer to a question, there is nothing to have changed.
        core = run(ScriptedCore([said("It is blue.")]), prompt="Make it plain to me what color it is")
        self.assertNotIn("have not written", core.quiet[-1][-1]["content"])

    def test_what_was_said_over_an_edit_with_only_its_files_name_is_kept(self):
        for over in ("page.html\n", "**page.html**\n\n", "page.html\n```\n"):
            self.assertEqual(chat.prose_before_tool_call(
                "I will make it blue.\n\n" + over + "<<<<<<< SEARCH\na\n=======\nb\n>>>>>>> REPLACE", "edit"),
                "I will make it blue.")
        self.assertEqual(chat.prose_before_tool_call("page.html\n<<<<<<< SEARCH\na", "edit"), "")
        self.assertEqual(chat.prose_before_tool_call("No call in it.", "edit"), "")

    def test_an_edits_blocks_under_write_are_not_held_back_for_a_look(self):
        with tempfile.TemporaryDirectory() as root:
            with open(os.path.join(root, "a.css"), "w") as file:
                file.write("".join("rule %d\n" % n for n in range(20)))
            known = chat.steps.Known(root)
            for content, held in (("h1 {}\n", "a.css"), ("<<<<<<< SEARCH\nrule 1\n=======\nrule one\n", ""),
                                  ("```css\n<<<<<<< HEAD\nrule 1\n", "")):
                self.assertEqual(known.unseen({"kind": "write", "argument": "a.css", "content": content}), held)

    def test_lines_rewritten_over_and_over_are_told_and_then_stopped(self):
        over = chat.steps.REWRITING_OVER
        with tempfile.TemporaryDirectory() as root:
            texts = ["WRITE: a.md\n```\nA budget page, take %d.\nIt adds up.\n```" % n for n in range(over + 4)]
            # The first is new, and each one after it goes over the one before.
            core = run(InAFolder(root, [said(text) for text in texts[:over + 1]] + [said("It is there.")]),
                       prompt="Write a summary", root=root)
            self.assertEqual(len([one for one in core.ran if one[0] == "write"]), over + 1)
            told = [n for n, sent in enumerate(core.sent) if sent and "rewritten what you wrote" in sent[-1]["content"]]
            self.assertEqual(told, [chat.steps.REWRITING_EVERY + 1, over + 1])
            self.assertIn(chat.REWRITTEN_ENOUGH.format("a.md", over), core.sent[-1][-1]["content"])
            self.assertEqual(core.reply, "It is there.")

    def test_what_is_a_rewrite_and_what_is_getting_on_with_it(self):
        with tempfile.TemporaryDirectory() as root:
            stuck = chat.steps.Stuck(root)
            edit = {"kind": "edit", "argument": "a.py"}

            def leaves(text, name="a.py"):
                call = dict(edit, argument=name)
                stuck.about_to(call)
                with open(os.path.join(root, name), "w") as file:
                    file.write(text)
                return stuck.rewriting(call, {"ok": True, "changed": [name]})
            with open(os.path.join(root, "a.py"), "w") as file:
                file.write("one\ntwo\nthree\nfour\n")
            # Lines that were there before, each changed once, and new ones.
            self.assertEqual([leaves("ONE\ntwo\nthree\nfour\n"), leaves("ONE\nTWO\nthree\nfour\n"),
                              leaves("ONE\nTWO\nthree\nfour\nfive\n")], [0, 0, 0])
            # Its own, gone over.
            self.assertEqual([leaves("One\nTWO\nthree\nfour\nfive\n"), leaves("oNe\nTWO\nthree\nfour\nfive\n")],
                             [1, 2])
            # Looking, failing, and the same lines moved further in are neither.
            for kind, result in (("read", {"ok": True}), ("edit", {"ok": False}), ("list", {"ok": True})):
                self.assertEqual(stuck.rewriting({"kind": kind, "argument": "a.py"}, result), 0)
            self.assertEqual(leaves("  oNe\n  TWO\nthree\nfour\nfive\n"), 0)
            # Another expert has it now, and is going over the same lines.
            stuck.handed_over()
            self.assertEqual(leaves("onE\nTWO\nthree\nfour\nfive\n"), 3)
            # A placeholder of its own filled in is getting on with it.
            self.assertEqual(leaves("a\nb\nc\nd\nTWO\nthree\nfour\nfive\n"), 0)
            self.assertEqual(leaves("A\nb\nc\nd\nTWO\nthree\nfour\nfive\n"), 1)
            # And so are trying it, and work on another file.
            stuck.rewriting({"kind": "run", "argument": "make"}, {"ok": False})
            self.assertEqual(leaves("Aa\nb\nc\nd\nTWO\nthree\nfour\nfive\n"), 1)
            self.assertEqual(leaves("new\n", "b.py"), 0)
            self.assertEqual(leaves("aA\nb\nc\nd\nTWO\nthree\nfour\nfive\n"), 1)
            # What cannot be told is not held against it.
            self.assertEqual(chat.steps.Stuck("").rewriting(edit, {"ok": True, "changed": ["a.py"]}), 0)

    def test_a_failure_is_forgotten_once_it_works_or_something_changes(self):
        stuck = chat.steps.Stuck()
        edit, read = {"kind": "edit", "argument": "a"}, {"kind": "read", "argument": "b"}
        no, yes = {"ok": False}, {"ok": True}
        self.assertEqual([stuck.failing(edit, no), stuck.failing(read, no), stuck.failing(edit, no)], [1, 1, 2])
        stuck.failing(read, yes)
        self.assertEqual([stuck.failing(edit, no), stuck.failing(read, no)], [3, 1])
        stuck.failing({"kind": "write", "argument": "c"}, {"ok": True, "changed": ["c"]})
        self.assertEqual(stuck.failing(edit, no), 1)
        # Python has no name for what it is at, and each script is another.
        self.assertEqual(stuck.failing({"kind": "python", "argument": "", "content": "x"}, no), 0)

    def test_an_edit_that_fails_unseen_comes_back_with_the_file(self):
        with tempfile.TemporaryDirectory() as root:
            with open(os.path.join(root, "style.css"), "w") as file:
                file.write("h1 { color: #222; }\n")

            class Refuses(InAFolder):
                def call(self, method, params=None):
                    out = super().call(method, params)
                    if method == "turn.tool" and params["call"]["kind"] == "edit":
                        return dict(out, ok=False, output="error: those lines are not in the file")
                    return out
            guess = lambda n: said("EDIT: style.css\n<<<<<<< SEARCH\nh1 { color: red%d; }" % n)
            core = run(Refuses(root, [guess(1), guess(2), said("It is #222.")]), prompt="Make the h1 blue", root=root)
            self.assertEqual(core.ran, [("list", "."), ("edit", "style.css"), ("read", "style.css"),
                                        ("edit", "style.css")])
            self.assertEqual(core.sent[1][-1]["content"], "error: those lines are not in the file" +
                             chat.IS_IN_IT.format("style.css", "h1 { color: #222; }\n"))
            # Seen by then, so not a second time.
            self.assertEqual(core.sent[2][-1]["content"], "error: those lines are not in the file")

    def test_which_files_a_request_has_seen(self):
        with tempfile.TemporaryDirectory() as root:
            for name in ("a.txt", "b.txt", "c.txt", "none.txt"):
                with open(os.path.join(root, name), "w") as file:
                    file.write("" if name == "none.txt" else "one\ntwo\nthree\n")
            known = chat.steps.Known(root)
            write = lambda name, text="new": {"kind": "write", "argument": name, "content": text}
            known.ran({"kind": "read", "argument": "./a.txt 1-2"}, {"ok": True})
            known.ran({"kind": "run", "argument": "cat b.txt"}, {"ok": True})
            self.assertEqual([known.unseen(write(n)) for n in ("a.txt", "b.txt", "c.txt")], ["", "", "c.txt"])
            self.assertEqual(known.unseen(write(os.path.join(root, "c.txt"))), "c.txt")
            # Nothing in it, not there, or most of it in what is to be written.
            self.assertEqual([known.unseen(write("none.txt")), known.unseen(write("new.txt")),
                              known.unseen(write("c.txt", "one\ntwo\nfour"))], ["", "", ""])
            known.ran({"kind": "read", "argument": "c.txt"}, {"ok": False})
            self.assertEqual(known.unseen(write("c.txt")), "c.txt")
            known.ran({"kind": "python", "argument": ""}, {"ok": True, "changed": ["c.txt"]})
            self.assertEqual(known.unseen(write("c.txt")), "")
            self.assertEqual(chat.steps.Known("").unseen(write("c.txt")), "")

    def test_a_file_named_by_its_whole_path_is_the_projects_on_windows_too(self):
        steps = chat.steps
        self.assertEqual([steps.project_path(p, "/home/me/p/") for p in ("/home/me/p/src/a.py", "./src/a.py", "src/a.py", "/home/me/other/a.py")],
                         ["src/a.py", "src/a.py", "src/a.py", "/home/me/other/a.py"])
        with mock.patch.object(steps, "os", types.SimpleNamespace(path=posixpath, sep="/")):
            self.assertEqual(steps.project_path(".\\a.py", "/p"), ".\\a.py")   # a name like any other there
        with mock.patch.object(steps, "os", types.SimpleNamespace(path=ntpath, sep="\\")):
            for root in ("C:\\Users\\me\\p", "C:/Users/me/p", "c:/users/me/p/"):
                self.assertEqual([steps.project_path(p, root) for p in
                                  ("C:\\Users\\me\\p\\src\\a.py", "C:/Users/me/p/src/a.py", ".\\src\\a.py", "C:\\Users\\me\\pp\\a.py")],
                                 ["src\\a.py", "src/a.py", "src\\a.py", "C:\\Users\\me\\pp\\a.py"], root)

    def test_which_files_a_request_names(self):
        named = chat.steps.files_named
        self.assertEqual(named("Write squares.py. Then README.md, two sentences on squares.py."),
                         ["squares.py", "README.md"])
        self.assertEqual(named("put it in docs/how-to.md (and in `style.css`)"), ["docs/how-to.md", "style.css"])
        for nothing in ("Make a server in Node.js with three.js", "Fetch https://example.com/index.html",
                        "Bump it to 1.7.2, e.g. in the header", "mail me@site.py", "", None):
            self.assertEqual(named(nothing), [], nothing)

    def test_a_file_is_there_wherever_in_the_project_it_is(self):
        with tempfile.TemporaryDirectory() as root:
            os.makedirs(os.path.join(root, "src", "deep"))
            os.makedirs(os.path.join(root, "node_modules"))
            for name in ("src/deep/a.py", "node_modules/b.js"):
                with open(os.path.join(root, name), "w") as file:
                    file.write("x")
            there = chat.steps.not_there
            self.assertEqual(there(root, ["a.py", "A.py", "b.js", "src/c.py"]), ["b.js", "src/c.py"])
            self.assertEqual(there(root, []), [])
            self.assertEqual(there("", ["a.py"]), [])
            # Too much to look all through says nothing rather than guess.
            most, chat.steps.LOOKED_THROUGH = chat.steps.LOOKED_THROUGH, 2
            try:
                self.assertEqual(there(root, ["gone.py"]), [])
            finally:
                chat.steps.LOOKED_THROUGH = most

    def test_an_early_all_done_goes_when_the_check_finds_more_to_do(self):
        core = run(saying_what_changed(ScriptedCore(
            [said("WRITE: a.txt\n```\nx\n```"), said("All done, it is finished."),
             said("WRITE: b.txt\n```\ny\n```"), said("Made a.txt and b.txt."), said("DONE")], auto_edits=True)),
            prompt="Make a.txt and b.txt")
        self.assertEqual(core.ran, [("write", "a.txt"), ("write", "b.txt")])
        self.assertEqual(core.reply, "Made a.txt and b.txt.")

    def test_a_write_names_the_file_it_changed_and_one_that_failed_names_none(self):
        core = ScriptedCore([said("WRITE: /home/user/a.txt\n```\nx\n```"),
                             said("EDIT: b.txt\n<<<<<<< SEARCH\nx\n=======\ny\n>>>>>>> REPLACE"),
                             said("Wrote it."), said("DONE")], auto_edits=True)
        original = core.call
        shown = []

        def call(method, params=None):
            out = original(method, params)
            if method == "turn.tool":
                out = dict(out, changed=["a.txt"] if params["call"]["kind"] == "write" else [],
                           ok=params["call"]["kind"] == "write")
            if method == "turn.show":
                shown.extend(a for a in params.get("actions", []) if "language" in a)
            return out
        core.call = call
        run(core, prompt="Write a.txt")
        self.assertEqual([a["language"] for a in shown], ["a.txt", ""])

    def test_after_an_edit_the_person_declined_it_is_not_pressed_to_do_it(self):
        core = run(ScriptedCore([said("WRITE: a.txt\n```\nx\n```"), said("Left it alone.")], approve=False),
                   prompt="Make a.txt")
        self.assertEqual(core.quiet, [])
        self.assertEqual(core.ran, [])
        self.assertEqual(core.reply, "Left it alone.")

    def test_a_call_left_as_the_answer_says_which_way_it_ended(self):
        repeated = {"attempted": "none", "call": {"kind": "read"}, "search": ""}
        self.assertEqual(chat.unanswered("READ: a", repeated, False, spent=False),
                         "kept trying the same thing and was stopped")
        self.assertIn("used all the actions", chat.unanswered("READ: a", repeated, False, spent=True))
        self.assertEqual(chat.unanswered("<tool_call>", {"attempted": "call"}, ""),
                         "wrote a tool call that could not be read")
        self.assertEqual(chat.unanswered("<tool_call>", {"attempted": "call"}, '"Context"'),
                         'was still writing a tool call when "Context" ran out. Raise it in Settings, Generation')

    def test_it_is_checked_only_so_many_times(self):
        rounds = []
        for i in range(chat.REVIEWS + 3):
            rounds += [said("Finished %d." % i), said("WRITE: f%d.txt\n```\nx\n```" % i)]
        core = run(saying_what_changed(ScriptedCore(rounds, auto_edits=True)), prompt="Make the files")
        self.assertEqual(len(core.quiet), chat.REVIEWS)
        self.assertEqual(core.ended["state"], "finished")


class ItsOwnToolFormat(unittest.TestCase):
    """A model whose template can write tools calls them the way it was trained to."""

    SEAT = {"native": True, "tools": "\n\nWORK WITH YOUR TOOLS", "text_tools": "\n\nVERB LINES"}

    def core(self, *rounds, **extra):
        return ScriptedCore(list(rounds), seat=self.SEAT, auto_edits=True, **extra)

    def test_a_call_runs_and_what_came_back_is_its_result(self):
        core = run(self.core(calling("read_file", "Let me look.", path="notes.txt"), said("It says hello.")))
        self.assertEqual(core.ran, [("read", "notes.txt")])
        asked, result = core.sent[1]
        self.assertEqual(asked["role"], "assistant")
        self.assertEqual(asked["content"], "Let me look.")
        self.assertEqual(asked["tool_calls"][0]["function"]["name"], "read_file")
        self.assertEqual(json.loads(asked["tool_calls"][0]["function"]["arguments"]), {"path": "notes.txt"})
        self.assertEqual(result["role"], "tool")
        self.assertEqual(result["tool_call_id"], asked["tool_calls"][0]["id"])
        self.assertEqual(result["content"], "ran read notes.txt")
        # What it said stays on the reply and the call was never on it.
        self.assertEqual(core.reply, "Let me look.\n\nIt says hello.")
        self.assertEqual(core.opened["system"], "You are helpful." + chat.MARKDOWN + "\n\nWORK WITH YOUR TOOLS")

    def test_a_call_it_got_wrong_is_told_so_and_is_not_run(self):
        core = run(self.core(calling("read_file", notes="x"), calling("read_file", path="notes.txt"),
                             said("It says hello.")))
        self.assertEqual(core.ran, [("read", "notes.txt")])
        self.assertEqual(core.sent[1][1]["role"], "tool")
        self.assertEqual(core.sent[1][1]["content"], chat.BAD_CALL.format("read_file needs path"))

    def test_a_model_that_cannot_get_a_call_right_is_not_asked_for_ever(self):
        core = run(self.core(*[calling("made_up") for _ in range(10)]))
        self.assertEqual(core.ran, [])
        self.assertLessEqual(len(core.sent), chat.NUDGES + 1)
        self.assertEqual(core.ended["state"], "finished")
        # And the person is told what it was, beside anything it did say.
        why = chat.MISFIRED.format("there is no tool called made_up")
        self.assertEqual(core.ended["reply"], "(" + why + ")")
        core = run(self.core(calling("made_up", "I will make it now."), *[calling("made_up") for _ in range(9)]))
        self.assertEqual(core.reply, "I will make it now.")
        self.assertNotIn("reply", core.ended)
        self.assertIn(why, core.actions)
        # One that is told so and then answers has answered.
        core = run(self.core(calling("made_up"), said("It cannot be done.")))
        self.assertEqual(core.reply, "It cannot be done.")
        self.assertNotIn(why, core.actions)
        # Nor is a check that nobody saw anything to tell of.
        core = run(self.core(calling("write_file", path="a.txt", content="x"), said("Made a.txt."),
                             *[calling("read_file") for _ in range(9)]), prompt="Make a.txt")
        self.assertEqual(core.reply, "Made a.txt.")
        self.assertLessEqual(len(core.quiet), chat.NUDGES + 1)
        self.assertFalse([a for a in core.actions if "could not be run" in a], core.actions)

    def test_it_may_still_write_a_line(self):
        core = run(self.core(said("READ: notes.txt"), said("It says hello.")))
        self.assertEqual(core.ran, [("read", "notes.txt")])
        self.assertEqual(core.sent[1][1]["role"], "user")

    def test_a_template_that_will_not_take_the_conversation_falls_back_on_the_lines(self):
        core = run(self.core(said("", no_native=True), said("READ: notes.txt"), said("It says hello.")))
        self.assertEqual(core.ran, [("read", "notes.txt")])
        self.assertTrue(core.systems[1].endswith("VERB LINES"))

    def test_a_reply_the_server_could_not_read_is_asked_for_once_more_and_then_in_lines(self):
        lost = said("$$ x", no_native=True, unread=True)
        core = run(self.core(lost, calling("read_file", path="notes.txt"), lost, said("It says hello.")))
        self.assertEqual((core.ran, core.reply), ([("read", "notes.txt")], "It says hello."))
        self.assertFalse([one for one in core.systems if one.endswith("VERB LINES")])
        core = run(self.core(lost, lost, said("READ: notes.txt"), said("It says hello.")))
        self.assertEqual((core.ran, core.reply), ([("read", "notes.txt")], "It says hello."))
        self.assertEqual([one.endswith("VERB LINES") for one in core.systems], [False, False, True, True])

    def test_a_handoff_is_a_call_and_the_next_expert_carries_on(self):
        core = run(self.core(calling("hand_off", "The page is done.", next_step="write the README for it"),
                             calling("write_file", path="README.md", content="# Page"), said("Both written.")))
        self.assertEqual(core.routes, ["programming", "writing"])
        self.assertEqual(core.ran, [("write", "README.md")])
        self.assertEqual(core.sent[1][1]["role"], "tool")
        self.assertEqual(core.sent[1][1]["content"],
                         chat.TAKES_OVER.format("Programming", "write the README for it").strip())
        self.assertEqual(core.reply, "The page is done.\n\nBoth written.")

    def test_an_expert_with_no_tool_format_reads_the_calls_as_what_was_done(self):
        log = [{"role": "assistant", "content": "Looking.",
                "tool_calls": [{"id": "1", "type": "function",
                                "function": {"name": "read_file", "arguments": '{"path": "a.txt"}'}}]},
               {"role": "tool", "tool_call_id": "1", "content": "hello"}]
        flat = chat.plain(log)
        self.assertEqual([m["role"] for m in flat], ["assistant", "user"])
        # As something done, in words: written as the call, a small model
        # copied it into its answer instead of making one.
        self.assertEqual(flat[0]["content"], "Looking.\n\nI read a.txt.")
        self.assertNotIn("tool_calls", flat[0])
        self.assertEqual(flat[1], {"role": "user", "content": "hello"})
        for name, arguments, words in (
                ("write_file", '{"path": "a.txt", "content": "secret text"}', "I wrote a.txt."),
                ("run_command", '{"command": "make test"}', "I ran make test."),
                ("hand_off", '{"next_step": "write the docs"}', "I handed on the next step, write the docs."),
                ("click", '{"x": 3}', "I used click."),
                ("read_file", "not json", "I read.")):
            self.assertEqual(chat.as_done({"name": name, "arguments": arguments}), words)

    def test_a_prompt_longer_than_the_context_lets_the_older_exchanges_go_and_asks_again(self):
        rounds = [calling("read_file", path="f%d.txt" % i) for i in range(6)]
        rounds += [said("", too_long=1200), said("Read them.")]
        core = run(self.core(*rounds))
        self.assertEqual(core.reply, "Read them.")
        self.assertEqual(len(core.sent[-1]), chat.RECENT)
        self.assertIn("What has been done", core.notes[-1])

    def test_with_nothing_left_to_let_go_it_says_the_request_does_not_fit(self):
        core = run(self.core(said("", too_long=1200)))
        self.assertEqual(core.ended["state"], "failed")
        self.assertEqual(core.ended["reason"], 'this request does not fit: 1200 of 1000 tokens. '
                                               'Raise "Context" in Settings, Generation.')

    def half(self, answer=""):
        """A page whose reply was cut off in the middle of the call."""
        return said(answer, hit_limit=True, output_tokens=900,
                    calls=[{"id": "1", "name": "write_file", "arguments": '{"path": "a.html", "content": "<h1>Hel'}])

    def test_a_call_the_length_limit_cut_off_is_told_that_and_not_that_it_was_wrong(self):
        core = run(self.core(self.half("Here it is."), calling("write_file", path="a.html", content="<h1>Hi"),
                             said("Written.")), prompt="hello")
        self.assertEqual(core.ran, [("write", "a.html")])
        asked, back = core.sent[1]
        # The half it wrote is no JSON, and no template takes that.
        self.assertEqual(asked["tool_calls"][0]["function"], {"name": "write_file", "arguments": "{}"})
        self.assertEqual(back, {"role": "tool", "tool_call_id": "1", "content": chat.CUT_OFF})
        self.assertEqual(core.reply, "Here it is.\n\nWritten.")
        # The same from one that was not cut off is a call it got wrong.
        core = run(self.core(dict(self.half(), hit_limit=False), said("Written.")), prompt="hello")
        self.assertEqual(core.sent[1][1]["content"], chat.BAD_CALL.format("its arguments are not valid JSON"))

    IN_THE_WORDS = '<tool_call>\n{"name": "write_file", "arguments": {"path": "a.html", "content": "<h1>Hel'

    def test_so_is_one_that_a_runtime_left_in_the_words(self):
        # MAX and others hand a call on as it was written, and the half of one
        # was called unreadable three times over, with no word of the limit.
        half = said("Here it is.\n" + self.IN_THE_WORDS, hit_limit=True, output_tokens=900)
        core = run(self.core(half, calling("write_file", path="a.html", content="<h1>Hi"), said("Written.")),
                   prompt="hello")
        self.assertEqual(core.ran, [("write", "a.html")])
        self.assertEqual(core.sent[1], [{"role": "assistant", "content": half["answer"]},
                                        {"role": "user", "content": chat.CUT_OFF}])
        self.assertEqual(core.reply, "Here it is.\n\nWritten.")
        # One that was not cut off is one that could not be read.
        core = run(self.core(dict(half, hit_limit=False), said("Written.")), prompt="hello")
        self.assertEqual(core.sent[1][1]["content"], chat.steps.nudge_for({"attempted": "call"}))

    def test_a_file_that_is_cut_off_each_time_is_given_up_on(self):
        words = said("WRITE: a.html\n```\n<h1>Hel", hit_limit=True, output_tokens=900)
        for one in (self.half(), words, dict(words, answer=self.IN_THE_WORDS)):
            core = run(self.core(*[one] * 9), prompt="hello")
            self.assertEqual(len(core.sent), 3)
            self.assertEqual(core.ran, [])
            self.assertEqual(core.ended["reply"], '(wrote a file until "Longest reply" ran out, each time. '
                                                  'Raise it in Settings, Generation)')
        # With something to read above it, that is what it says of it.
        core = run(self.core(*[self.half("Here it is.")] * 9), prompt="hello")
        self.assertIn('cut short: "Longest reply" ran out', core.actions)
        self.assertTrue(core.reply.startswith("Here it is."))


class OneRound(unittest.TestCase):
    def test_an_answer_is_one_round_and_is_remembered(self):
        core = run(ScriptedCore([said("It says hello.")]))
        self.assertEqual(core.reply, "It says hello.")
        self.assertEqual(core.ended["state"], "finished")
        self.assertTrue(core.ended["remember"])
        self.assertNotIn("reply", core.ended)
        self.assertEqual((core.ended["mood"], core.ended["status"]), ("idle", ""))
        self.assertEqual(core.sent, [[]])
        self.assertEqual(core.paragraphs, [False])
        self.assertIn(("thinking", "Programming is reading"), core.moods)

    def test_the_instructions_are_the_persons_prompt_then_how_replies_are_drawn_then_the_tools(self):
        core = run(ScriptedCore([said("Hi.")]))
        self.assertEqual(core.opened["system"], "You are helpful." + chat.MARKDOWN + "\n\nTOOLS")
        self.assertEqual(core.opened["history"], 24)
        self.assertEqual(core.opened["share"], 0.75)

    def test_the_search_tool_is_described_only_when_it_is_on(self):
        core = run(ScriptedCore([said("Hi.")]), web_search=True)
        self.assertEqual(core.opened["system"],
                         "You are helpful." + chat.MARKDOWN + "\n\nSEARCH TOOLS\n\nTOOLS")

    def test_an_expert_that_calls_its_tools_is_told_of_the_search_as_one_of_them(self):
        # And of the line again once its calls are given up on.
        seat = {"native": True, "native_search": "\n\nCALL IT", "text_tools": "\n\nLINES"}
        core = run(ScriptedCore([said("", no_native=True), said("Hi.")], seat=seat), web_search=True)
        self.assertEqual(core.systems, ["You are helpful." + chat.MARKDOWN + "\n\nCALL IT\n\nTOOLS",
                                        "You are helpful." + chat.MARKDOWN + "\n\nSEARCH TOOLS\n\nLINES"])
        core = run(ScriptedCore([said("Hi.")], seat=seat))
        self.assertEqual(core.opened["system"], "You are helpful." + chat.MARKDOWN + "\n\nTOOLS")

    def test_how_hard_to_think_is_no_line_of_the_instructions(self):
        # Every model is told by the core, with the round: one here through
        # its own template, where a line in the instructions was read as part
        # of them by all but gpt-oss, and a provider's as a field.
        for seat in ({}, {"native": True}, {"remote": True}):
            core = run(ScriptedCore([said("Hi.")], seat=dict(seat, takes_effort=True, effort="high")), effort="high")
            self.assertNotIn("Reasoning", core.opened["system"])
            self.assertNotIn("high", core.opened["system"])

    def test_without_tools_or_search_a_turn_is_one_round_whatever_it_says(self):
        core = run(ScriptedCore([said("READ: notes.txt")], seat={"workshop": False, "tools": ""}))
        self.assertEqual(len(core.sent), 1)
        self.assertEqual(core.ran, [])
        # A call left where the answer goes is never shown as the answer, and
        # with no folder open it is said why nothing ran.
        self.assertEqual(core.ended["reply"],
                         "(reached for the project with no folder open. Open one to let it work there)")
        # Remembered all the same, as it was said: the history is what the
        # model said, not what was said about it.
        self.assertTrue(core.ended["remember"])

    def test_a_reasoning_model_that_never_answered_is_told_apart_from_one_that_said_nothing(self):
        thought = run(ScriptedCore([said("", hit_limit=True, output_tokens=40)]))
        self.assertEqual(thought.ended["reply"], '(thought until "Longest reply" ran out. Raise it in '
                                                 'Settings, Generation, or lower the effort)')
        self.assertFalse(thought.ended["remember"])
        # Asked to say something, a couple of times, before that is the end.
        quiet = run(ScriptedCore([said("", output_tokens=3) for _ in range(chat.NUDGES + 1)]))
        self.assertEqual(quiet.sent[1][-1]["content"], chat.SAID_NOTHING)
        self.assertEqual(len(quiet.sent), chat.NUDGES + 1)
        self.assertEqual(quiet.ended["reply"], "(stopped without answering)")
        # A round that produced nothing at all is not dressed up as anything.
        nothing = run(ScriptedCore([said("", output_tokens=0)]))
        self.assertNotIn("reply", nothing.ended)

    def test_a_reply_cut_off_says_which_setting_ran_out(self):
        # 300 tokens of prompt in a context of 1000: 40 more is the longest
        # reply, and 690 is all there was room for.
        for tokens, setting in ((40, '"Longest reply"'), (690, '"Context"')):
            cut = dict(hit_limit=True, prompt_tokens=300, output_tokens=tokens)
            for seat in ({}, {"workshop": False, "tools": ""}):
                core = run(ScriptedCore([said("One, two, thr", **cut)], seat=seat))
                self.assertEqual(core.reply, "One, two, thr")
                self.assertEqual(core.actions, ["cut short: %s ran out" % setting])
                self.assertEqual(core.ended["state"], "finished")
                self.assertTrue(core.ended["remember"])
                core = run(ScriptedCore([said("", **cut)], seat=seat))
                self.assertEqual(core.ended["reply"], "(thought until %s ran out. Raise it in Settings, "
                                                      "Generation, or lower the effort)" % setting)
                self.assertEqual(core.actions, [])
        # It is said of the answer on screen, not of a look at the work after it.
        wrote = said("WRITE: a.txt\n```\nx\n```")
        cut = dict(hit_limit=True, prompt_tokens=300, output_tokens=40)
        for answer, check, says in ((said("Made a.txt."), said("It is all there, and", **cut), False),
                                    (said("Made a.txt, whi", **cut), said("DONE"), True)):
            core = run(ScriptedCore([wrote, answer, check], auto_edits=True), prompt="Make a.txt")
            self.assertEqual(len(core.quiet), 1)
            self.assertEqual(core.reply, answer["answer"])
            self.assertEqual(any("cut short" in line for line in core.actions), says)

    NO = "I\u2019m sorry, but I can\u2019t tell jokes. The available functions are about files."

    def test_a_question_turned_down_for_want_of_a_tool_is_asked_again_with_none(self):
        # LFM2.5 1.2B said so to 74 of 120 everyday questions, and Llama 3.2
        # to some. What it said comes off, and it does not read it either.
        core = run(ScriptedCore([said(self.NO), said("Why did the hen cross the road?")]), prompt="Tell me a joke.")
        self.assertEqual(core.reply, "Why did the hen cross the road?")
        self.assertEqual(core.offered, [True, False])
        self.assertEqual(core.systems[1], "You are helpful." + chat.MARKDOWN)
        self.assertEqual(core.sent[1], core.sent[0])
        # Once: what it says then is its answer.
        core = run(ScriptedCore([said(self.NO), said("I can't."), said("More.")]), prompt="Tell me a joke.")
        self.assertEqual(core.reply, "I can't.")
        # And with nothing to read then, what it said first is put back.
        core = run(ScriptedCore([said(self.NO), said("READ: jokes.txt")]), prompt="Tell me a joke.")
        self.assertEqual(core.reply, self.NO)
        self.assertEqual(core.ran, [])

    def test_what_is_work_or_looked_into_or_said_by_a_provider_stands(self):
        for prompt, rounds, seat in (("Fix the tests.", [said("I can't do that."), said("DONE")], {}),
                                     ("What is in notes.txt?", [said("I can't see it.")], {}),
                                     ("Who won?", [said("READ: notes.md"), said("I can't tell.")], {}),
                                     # It cannot know this, and might make it up if it was pressed.
                                     ("What is the weather like today?", [said("I can't look outside.")], {}),
                                     ("When is my birthday?", [said("I don't have that.")], {}),
                                     ("Tell me a joke.", [said(self.NO)], {"remote": True})):
            core = run(ScriptedCore(rounds, seat=seat), prompt=prompt)
            self.assertNotIn(False, core.offered, prompt)
            self.assertTrue(core.reply, prompt)

    def test_a_file_that_is_asked_about_and_is_not_there_is_not_made_up(self):
        with tempfile.TemporaryDirectory() as root:
            def asked(prompt, *rounds):
                core = ScriptedCore([said("READ: login.txt"), *rounds])
                looked = core.call

                def call(method, params=None):
                    out = looked(method, params)
                    if method == "turn.tool" and params["call"]["kind"] == "read":
                        out = dict(out, ok=False, summary="login.txt does not exist")
                    return out
                core.call = call
                return run(core, prompt=prompt, root=root)
            write = said("WRITE: login.txt\n```\npassword123\n```")
            core = asked("What is the password in login.txt?", write, said("There is no login.txt."))
            self.assertEqual(core.ran, [("read", "login.txt")])
            self.assertTrue(core.sent[1][-1]["content"].endswith(chat.NONE_SUCH.format("login.txt")))
            self.assertEqual(core.sent[2][-1]["content"], chat.NOT_TO_MAKE.format("login.txt"))
            self.assertEqual(core.reply, "There is no login.txt.")
            # It is told once, and the second time it is not offered the tools.
            core = asked("What is the password in login.txt?", write, write, said("It is not there."))
            self.assertEqual(core.ran, [("read", "login.txt")])
            self.assertEqual(core.offered, [True, True, True, False])
            self.assertEqual(core.reply, "It is not there.")
            # One that only goes on looking has its answer given for it.
            again = said("READ: login.txt")
            core = asked("What is the password in login.txt?", again, again, again, again)
            self.assertEqual(core.reply, "login.txt is not in the project.")
            self.assertEqual(core.ended["state"], "finished")
            # Asked for, it is made, and so is any other file.
            for prompt, made in (("Is there a login.txt? If not, create one.", "login.txt"),
                                 ("What is the capital of France? Save it to login.txt.", "login.txt"),
                                 ("Make login.txt.", "login.txt"), ("What is the password in login.txt?", "found.txt")):
                core = asked(prompt, said("WRITE: %s\n```\nParis\n```" % made), said("Made."), said("DONE"))
                self.assertIn(("write", made), core.ran, prompt)

    def test_only_what_says_no_is_taken_for_it(self):
        for no in (self.NO, "I don't have access to real-time data.", "Unfortunately, I am unable to answer that.",
                   "That's a question outside of my tools.", "There is no function for that.",
                   "My capabilities are focused on project work."):
            self.assertTrue(chat.turned_down(no), no)
        for yes in ("Jupiter.", "You can't divide by zero.", "The function returns 4, not 5.", "",
                    "Hello! How can I help?", "A tomato is a fruit, though cooks say it is not.",
                    "Here a closure holds the function's names. Outside of the function they are not seen.",
                    self.NO + " But here is one. " + "Knock, knock. " * 50):
            self.assertFalse(chat.turned_down(yes), yes)

    def test_the_expert_is_loaded_for_work_or_for_a_question(self):
        for prompt, work in (("Tell me a joke.", False), ("Write a haiku about rain.", False), ("Is a tomato a fruit?", False),
                             ("What can I cook with eggs?", False), ("Make a page about rain.", True),
                             ("When is it? See notes.txt.", True), ("What does this project do?", True),
                             ("Run the tests", True), ("Change red to blue", True), ("What does the code do?", True)):
            self.assertEqual(run(ScriptedCore([said("Fine."), said("DONE")]), prompt=prompt).for_work, [work], prompt)
        # What goes on from work is work, and so is a step handed on.
        self.assertEqual(run(ScriptedCore([said("Fine.")]), prompt="And in blue?", worked=True).for_work, [True])
        core = run(ScriptedCore([said("HANDOFF: write the README"), said("Here."), said("DONE")]), prompt="Tell me a joke.")
        self.assertEqual(core.for_work, [False, True])

    def test_a_round_with_no_tools_that_says_nothing_is_asked_for_its_answer(self):
        # gpt-oss lost its way in a message's header, so all it wrote was
        # thinking, and a plain chat ended there with nothing to show.
        lost = said("", output_tokens=12, reasoning="Let's check the monthly page.")
        nowhere = {"workshop": False, "tools": ""}
        for searching in (False, True):
            core = run(ScriptedCore([lost, said("There is no monthly page.")], seat=nowhere), web_search=searching)
            self.assertEqual(core.sent[1][-1]["content"], chat.NO_ANSWER)
            self.assertEqual(core.reply, "There is no monthly page.")
            self.assertTrue(core.ended["remember"])
        # So is the round that answers once the actions are spent.
        core = run(ScriptedCore([said("READ: a.txt"), said("READ: b.txt"), lost, said("It is short.")]), actions=1)
        self.assertEqual(core.offered, [True, True, False, False])
        self.assertEqual(core.sent[3][-1]["content"], chat.NO_ANSWER)
        self.assertEqual(core.reply, "It is short.")
        # A couple of times, and then it is said that there was no answer. One
        # that ran out of room to think has not lost its way.
        core = run(ScriptedCore([lost for _ in range(9)], seat=nowhere))
        self.assertEqual(len(core.sent), chat.NUDGES + 1)
        self.assertEqual(core.ended["reply"], "(stopped without answering)")
        core = run(ScriptedCore([said("", hit_limit=True, output_tokens=40)], seat=nowhere))
        self.assertEqual(len(core.sent), 1)


class Routing(unittest.TestCase):
    def test_an_attachment_is_part_of_what_is_routed_and_said_while_it_is_read(self):
        core = run(ScriptedCore([said("Docs.")]), prompt="What does this say?",
                   attachments=["readme.md"])
        self.assertEqual(core.routed["expert"], "writing")
        self.assertEqual(core.routed["source"], "keywords")
        self.assertIn(("thinking", "Writing is reading the attachments"), core.moods)
        pinned = run(ScriptedCore([said("Code.")]), prompt="What does this say?",
                     attachments=["readme.md"], pinned="programming")
        self.assertEqual(pinned.routed["expert"], "programming")
        self.assertEqual(pinned.routed["source"], "pinned")

    def test_a_turn_stopped_while_it_was_routed_fails_quietly(self):
        core = run(ScriptedCore([], cancel=True))
        self.assertEqual(core.ended["state"], "failed")
        self.assertEqual(core.ended["reason"], "canceled before routing finished")
        self.assertEqual((core.ended["mood"], core.ended["status"]), ("idle", ""))
        self.assertNotIn("turn.load", core.calls)

    def test_no_model_to_answer_is_said_plainly(self):
        core = run(ScriptedCore([], has_model=False))
        self.assertEqual(core.ended["reason"], chat.NO_MODEL)
        self.assertEqual((core.ended["mood"], core.ended["status"]), ("error", "no experts configured"))

    def test_a_load_that_was_stopped_is_canceled_and_one_that_failed_says_why(self):
        stopped = run(ScriptedCore([], seat={"ok": False, "error": "stopped"}))
        self.assertEqual(stopped.ended["state"], "canceled")
        self.assertEqual(stopped.ended["mood"], "idle")
        failed = run(ScriptedCore([], seat={"ok": False, "error": "out of memory"}))
        self.assertEqual(failed.ended["state"], "failed")
        self.assertEqual(failed.ended["reason"], "out of memory")
        self.assertEqual((failed.ended["mood"], failed.ended["status"]), ("error", "out of memory"))
        self.assertNotIn("turn.open", failed.calls)

    def test_a_route_that_could_not_be_had_fails_the_turn_and_leaves_the_seats_alone(self):
        class Broken(ScriptedCore):
            def call(self, method, params=None):
                if method == "delegator.ready":
                    raise rpc.CoreError("the delegator would not load")
                return super().call(method, params)
        core = run(Broken([]))
        self.assertEqual(core.ended["reason"], "routing failed: the delegator would not load")
        self.assertEqual(core.ended["status"], core.ended["reason"])
        self.assertFalse(core.ended["unlink"])


class Fitting(unittest.TestCase):
    def test_a_conversation_over_its_share_is_refused_when_set_to_stop(self):
        core = run(ScriptedCore([said("Never.")], used=800, size=1000, older=2), overflow="stop")
        self.assertEqual(core.ended["reason"], 'this conversation no longer fits: 800 of 1000 tokens. '
                                               'Raise "Context" in Settings, Generation, or start a '
                                               'new chat.')
        self.assertEqual(core.ended["status"], "context full")
        self.assertEqual(core.sent, [])
        # A new chat would be no shorter than one with nothing said in it yet.
        core = run(ScriptedCore([said("It fits.")], used=800, size=1000), overflow="stop")
        self.assertEqual(core.reply, "It fits.")

    def test_a_conversation_within_its_share_is_fitted_and_what_went_is_said(self):
        core = run(ScriptedCore([said("Fine.")], used=750, size=1000, dropped=4), overflow="stop")
        self.assertEqual(core.fitted, {"turn": 3, "policy": "stop", "budget": 750})
        self.assertEqual(core.actions[0], "dropped 2 earlier exchanges to stay inside the context")
        one = run(ScriptedCore([said("Fine.")], dropped=2))
        self.assertEqual(one.actions[0], "dropped 1 earlier exchange to stay inside the context")
        none = run(ScriptedCore([said("Fine.")]))
        self.assertEqual(none.actions, [])

    def test_what_the_runtime_counts_longer_is_made_room_for_with_the_chats_older_exchanges(self):
        # Seven hundred tokens by our count and 1,100 by its own: 350 over what
        # a prompt may take, which two exchanges of 200 make up for.
        core = run(ScriptedCore([said("", too_long=1100), said("Fine.")], used=700, older=6))
        self.assertEqual(core.reply, "Fine.")
        self.assertEqual(core.fitted["free"], 350)
        self.assertEqual(core.actions, ["dropped 2 earlier exchanges to stay inside the context"])
        self.assertEqual(core.ended["state"], "finished")
        # As often as it takes, and then there is nothing left to let go.
        core = run(ScriptedCore([said("", too_long=1100)] * 5, used=700, older=6))
        self.assertEqual(core.ended["reason"], 'this request does not fit: 1100 of 1000 tokens. '
                                               'Raise "Context" in Settings, Generation.')
        self.assertEqual(len(core.sent), 3)
        self.assertEqual(core.older, 0)
        # Nor is any for one who would rather be told.
        core = run(ScriptedCore([said("", too_long=1100), said("Never.")], used=700, older=6), overflow="stop")
        self.assertEqual(core.ended["state"], "failed")
        self.assertEqual(core.older, 6)
        # One that turns down less than it was taken to hold holds less.
        core = run(ScriptedCore([said("", too_long=600), said("Fine.")], used=500, older=4))
        self.assertEqual(core.fitted["free"], 150)
        self.assertEqual(core.older, 2)

    def test_a_prompt_too_long_for_a_provider_is_shortened_and_then_somebody_elses(self):
        full = said("", too_long=1100, error="Claude would not take the request: prompt is too long")
        core = run(ScriptedCore([full, said("Fine.")], used=700, older=6))
        self.assertEqual((core.reply, core.routes), ("Fine.", ["programming"]))
        self.assertEqual(core.actions, ["dropped 2 earlier exchanges to stay inside the context"])
        core = run(ScriptedCore([full, said("Fine.")], used=700))
        self.assertEqual((core.reply, core.routes), ("Fine.", ["programming", "writing"]))
        core = run(ScriptedCore([full], used=700), pinned="programming")
        self.assertEqual(core.ended["reason"], full["error"])

    def test_only_a_prompt_that_was_read_says_how_full_the_context_is(self):
        # What one expert was asked says nothing of the next one's context, and
        # the length of one that was turned down is a guess. Taken for how full
        # it was, the whole chat before the prompt went for nothing.
        for first, extra in ((calling("hand_off", next_step="write the README"), {}),
                             (said("", error="cannot connect"), {}),
                             (said("", no_native=True), {})):
            core = run(ScriptedCore([dict(first, prompt_tokens=900), said("Fine.", prompt_tokens=300)],
                                    seat={"native": True, "text_tools": "\n\nTOOLS"}, used=500, older=4, **extra))
            self.assertEqual(core.reply, "Fine.", first)
            self.assertEqual(core.older, 4, first)

    def test_a_note_for_the_next_round_waits_for_one_that_reads_it(self):
        for turned_down in (said("", too_long=1100), said("", no_native=True)):
            core = run(ScriptedCore([said("again again", looped=True), turned_down, said("Plainly."), said("DONE")],
                                    seat={"native": True, "text_tools": "\n\nTOOLS"}, used=700, older=6))
            self.assertTrue(core.systems[2].endswith(chat.REPEATED_ITSELF))
            self.assertEqual(core.reply, "Plainly.")

    def test_work_under_way_takes_the_room_of_what_was_said_before_it(self):
        # Past six hundred of the thousand it is crowded. The chat's older
        # exchanges go together, and what the prompt has done so far stays.
        rounds = [said("READ: f%d.txt" % i, prompt_tokens=tokens) for i, tokens in enumerate((560, 700, 350))]
        core = run(ScriptedCore([*rounds, said("Read them.", prompt_tokens=400)], used=500, older=4))
        self.assertEqual(core.reply, "Read them.")
        self.assertEqual([one for one in core.actions if "dropped" in one],
                         ["dropped 2 earlier exchanges to stay inside the context"])
        self.assertEqual([len(sent) for sent in core.sent], [0, 2, 4, 6])
        self.assertEqual(core.notes, ["", "", "", ""])


class Tools(unittest.TestCase):
    def test_a_call_is_run_its_line_comes_off_and_its_result_goes_back(self):
        core = run(ScriptedCore([said("Let me look.\nREAD: notes.txt"), said("It says hello.")]))
        self.assertEqual(core.ran, [("read", "notes.txt")])
        self.assertEqual(core.reply, "Let me look.\n\nIt says hello.")
        self.assertEqual(core.actions, ["read notes.txt"])
        self.assertEqual(core.paragraphs, [False, True])
        self.assertEqual(core.sent[1], [
            {"role": "assistant", "content": "Let me look.\nREAD: notes.txt"},
            {"role": "user", "content": "ran read notes.txt"},
        ])
        self.assertIn(("thinking", "read notes.txt"), core.moods)

    def test_what_it_supposes_it_will_see_is_not_kept_beside_what_it_saw(self):
        core = run(ScriptedCore([said("Let me look.\nREAD: notes.txt\n1 | Bye.\n2 | See you.\n\nIt says bye."),
                                 said("It says hello.")]))
        self.assertEqual(core.reply, "Let me look.\n\nIt says hello.")
        self.assertEqual(core.sent[1], [
            {"role": "assistant", "content": "Let me look.\nREAD: notes.txt"},
            {"role": "user", "content": "ran read notes.txt"},
        ])
        # A second call stays, to be told of. What a write or a command has
        # under its line is its own.
        cut = chat.up_to_the_call
        self.assertEqual(cut("FIND: Total\napp.js:3: Total\nREAD: app.js\n1 | let a",
                             {"kind": "find", "argument": "Total", "unrun": "READ: app.js"}),
                         "FIND: Total\nREAD: app.js")
        for reply, kind in (("WRITE: a.txt\n```\nhi\n```", "write"), ("RUN: cat <<X\nhi\nX", "run"),
                            ("I will read it.", "read")):
            self.assertEqual(cut(reply, {"kind": kind}), reply)

    def test_the_same_call_with_nothing_changed_is_not_run_again_and_twice_ends_the_tools(self):
        core = run(ScriptedCore([said("READ: a.txt"), said("READ: a.txt"), said("Done."), said("Never.")]))
        self.assertEqual(core.ran, [("read", "a.txt")])
        self.assertEqual(len(core.sent), 3)
        # Told once, and it carries on with its tools.
        self.assertEqual(core.sent[2][-1], {"role": "user", "content": chat.steps.REPEAT_NUDGE.format("request")})
        self.assertIn("TOOLS", core.systems[2])
        self.assertEqual(core.reply, "Done.")
        self.assertNotIn("reply", core.ended)
        self.assertTrue(core.ended["remember"])

        # A second repeat in the same prompt ends the tools: the next round
        # answers with none offered.
        twice = run(ScriptedCore([said("READ: a.txt"), said("READ: a.txt"), said("READ: a.txt"),
                                  said("From what I have.")]))
        self.assertEqual(twice.ran, [("read", "a.txt")])
        self.assertEqual(twice.sent[3][-1], {"role": "user", "content": chat.ALREADY_DONE})
        self.assertEqual(twice.systems[3], "You are helpful." + chat.MARKDOWN)
        self.assertEqual(twice.reply, "From what I have.")

        # The change it made last is told that it is in the file.
        edit = "EDIT: a.txt\n<<<<<<< SEARCH\nx\n=======\ny\n>>>>>>> REPLACE"
        edited = run(saying_what_changed(ScriptedCore([said("READ: a.txt"), said(edit), said(edit), said("Fixed."),
                                                       said("DONE")], auto_edits=True)), prompt="Fix a.txt.")
        self.assertEqual(edited.ran.count(("edit", "a.txt")), 1)
        self.assertEqual(edited.sent[3][-1]["content"], chat.steps.WENT_IN.format("a.txt"))
        self.assertEqual(edited.reply, "Fixed.")

        # A file changed since is a different file to read.
        changed = ScriptedCore([said("READ: a.txt"), said("WRITE: a.txt\n```\nx\n```"),
                                said("READ: a.txt"), said("Fixed.")], auto_edits=True)
        original = changed.call

        def call(method, params=None):
            out = original(method, params)
            if method == "turn.tool" and params["call"]["kind"] == "write":
                out = dict(out, changed=["a.txt"])
            return out
        changed.call = call
        run(changed)
        self.assertEqual(changed.ran, [("read", "a.txt"), ("write", "a.txt"), ("read", "a.txt")])

    def test_a_write_is_asked_about_and_a_no_takes_back_what_was_said_about_it(self):
        core = run(ScriptedCore([said("Before.\nREAD: a.txt"), said("Writing.\nWRITE: a.txt\n```\nx\n```"),
                                 said("Left alone.")], approve=False))
        self.assertEqual(core.asked_edit, ["a.txt"])
        # While the person decides, the turn shows what it said and not the call.
        self.assertEqual(core.replies_during_asks, ["Before.\n\nWriting."])
        self.assertNotIn(("write", "a.txt"), core.ran)
        self.assertEqual(core.actions, ["read a.txt", "declined the edit to a.txt"])
        self.assertEqual(core.sent[2][-1], {"role": "user", "content": chat.DECLINED})
        self.assertEqual(core.reply, "Before.\n\nLeft alone.")

    def test_a_yes_writes_and_the_diff_is_kept_as_the_file_it_is(self):
        shown = []

        class Watching(ScriptedCore):
            def call(self, method, params=None):
                if method == "turn.show":
                    shown.extend(params.get("actions", []))
                return super().call(method, params)
        core = run(saying_what_changed(Watching([said("WRITE: a.txt\n```\nx\n```"), said("Written.")])))
        self.assertEqual(core.ran, [("write", "a.txt")])
        self.assertEqual(shown, [{"summary": "write a.txt", "body": "the diff", "language": "a.txt",
                                  "picture": ""}])
        self.assertEqual(core.reply, "Written.")

    def test_with_auto_on_a_write_is_not_asked_about_and_a_write_may_be_made_twice(self):
        core = run(ScriptedCore([said("WRITE: a.txt\n```\nx\n```"), said("WRITE: a.txt\n```\ny\n```"),
                                 said("Done.")], auto_edits=True))
        self.assertEqual(core.asked_edit, [])
        self.assertEqual(core.ran, [("write", "a.txt"), ("write", "a.txt")])

    def test_the_last_action_is_told_it_is_the_last_and_one_still_calling_is_asked_to_answer(self):
        rounds = [said("READ: f%d.txt" % i) for i in range(3)]
        core = run(ScriptedCore(rounds + [said("One more.\nREAD: last.txt"), said("Shakespeare."),
                                          said("Never asked.")]), actions=3)
        self.assertEqual(len(core.sent), 5)
        self.assertEqual(len(core.ran), 3)
        self.assertNotIn(("read", "last.txt"), core.ran)
        self.assertTrue(core.sent[3][-1]["content"].endswith(chat.LAST_ACTION))
        self.assertFalse(core.sent[2][-1]["content"].endswith(chat.LAST_ACTION))
        # The call it made instead of answering goes back unrun, and the round
        # after is offered no tools.
        self.assertEqual(core.sent[-1][-2:], [
            {"role": "assistant", "content": "One more.\nREAD: last.txt"},
            {"role": "user", "content": chat.NOT_RUN},
        ])
        self.assertTrue(all("TOOLS" in system for system in core.systems[:-1]))
        self.assertEqual(core.systems[-1], "You are helpful." + chat.MARKDOWN)
        # The call's line is off the reply, and what was said before it stays.
        self.assertEqual(core.reply, "One more.\n\nShakespeare.")
        self.assertNotIn("reply", core.ended)
        self.assertTrue(core.ended["remember"])

    def test_a_turn_that_calls_even_with_no_tools_offered_says_so(self):
        rounds = [said("READ: f%d.txt" % i) for i in range(4)]
        core = run(ScriptedCore(rounds + [said("Never asked.")]), actions=2)
        self.assertEqual(len(core.sent), 4)
        self.assertEqual(core.ended["reply"], '(used all the actions this request may take. Ask again '
                                              'to carry on, or raise "Actions per prompt" in Settings, '
                                              'Tools)')
        self.assertTrue(core.ended["remember"])

    def test_a_picture_goes_with_the_result_to_a_model_that_sees_and_is_named_to_one_that_does_not(self):
        sees = run(ScriptedCore([said("SCREENSHOT: "), said("A window.")], pictures="p1"))
        self.assertEqual(sees.sent[1][-1], {"role": "user", "content": "ran screenshot ", "pictures": "p1"})
        blind = run(ScriptedCore([said("SCREENSHOT: "), said("A window.")], pictures="p1", sees=False))
        self.assertEqual(blind.sent[1][-1], {"role": "user", "content": "ran screenshot " + chat.TEXT_ONLY})

    def test_a_call_is_not_looked_for_without_a_workshop_but_a_search_is(self):
        core = run(ScriptedCore([said("SEARCH: news"), said("Here.")],
                                seat={"workshop": False, "tools": ""}), web_search=True)
        self.assertEqual(core.searched, ["news"])
        self.assertEqual(len(core.sent), 2)


class Loop(unittest.TestCase):
    """A prompt worked until it is done, by whoever fits each step."""

    def test_a_prompt_is_worked_past_a_dozen_actions_until_it_answers(self):
        rounds = [said("READ: f%d.txt" % i) for i in range(20)] + [said("All twenty read.")]
        core = run(ScriptedCore(rounds))
        self.assertEqual(len(core.ran), 20)
        self.assertEqual(core.reply, "All twenty read.")
        self.assertNotIn("reply", core.ended)
        self.assertTrue(core.ended["remember"])

    def test_what_it_is_shown_only_grows_so_the_model_reads_only_what_is_new(self):
        rounds = [said("READ: f%d.txt" % i, prompt_tokens=50 + i) for i in range(10)] + [said("Read.")]
        core = run(ScriptedCore(rounds))
        # Every round continues the one before it, under the same instructions:
        # anything that changes near the start is read again, all of it.
        self.assertEqual(len(set(core.systems)), 1)
        self.assertEqual(set(core.notes), {""})
        for before, after in zip(core.sent, core.sent[1:]):
            self.assertEqual(after[:len(before)], before)

    def test_the_older_exchanges_go_together_once_the_context_is_nearly_full(self):
        # Of a context of 1000, a conversation may take 750 and is crowded at 600.
        rounds = [said("READ: f%d.txt" % i, prompt_tokens=100 * i) for i in range(8)] + [said("Read.")]
        core = run(ScriptedCore(rounds))
        self.assertEqual(len(core.sent[7]), 14)
        self.assertEqual(core.notes[7], "")
        # The round after one of 700 keeps the last few, and an account of the
        # rest beside the request, not in the instructions.
        self.assertEqual(len(core.sent[8]), chat.RECENT)
        self.assertEqual(core.sent[8][0]["role"], "assistant")
        self.assertIn("What has been done for this request so far", core.notes[8])
        self.assertIn("- read f0.txt", core.notes[8])
        self.assertEqual(core.systems[8], core.systems[0])

    def test_an_expert_hands_off_and_the_next_one_carries_on_with_the_conversation(self):
        core = run(ScriptedCore([said("The page is done.\nHANDOFF: write the README for it"),
                                 said("WRITE: README.md\n```\n# Page\n```"), said("Both written.")],
                                auto_edits=True))
        # Routed on the step: keywords here, which read README as Writing's.
        self.assertEqual(core.routes, ["programming", "writing"])
        self.assertEqual(core.loads, 2)
        self.assertEqual(core.opens, 2)
        self.assertIn("Writing takes over: write the README for it", core.actions)
        self.assertEqual(core.sent[1][-1]["content"],
                         chat.TAKES_OVER.format("Programming", "write the README for it").strip())
        self.assertEqual(core.ran, [("write", "README.md")])
        # The HANDOFF line is off the reply, and the words before it stay.
        self.assertEqual(core.reply, "The page is done.\n\nBoth written.")

    def test_a_handoff_nobody_fits_better_carries_on_with_the_same_expert(self):
        core = run(ScriptedCore([said("HANDOFF: tidy the python module"), said("Tidied.")]))
        self.assertEqual(core.routes, ["programming"])
        self.assertEqual(core.loads, 1)
        self.assertEqual(core.sent[1][-1]["content"],
                         chat.CARRY_ON.format("tidy the python module").strip())

    def test_a_prompt_sent_to_one_expert_stays_with_it(self):
        core = run(ScriptedCore([said("HANDOFF: write the README"), said("Done myself.")]),
                   pinned="programming")
        self.assertEqual(core.routes, ["programming"])
        self.assertEqual(core.sent[1][-1]["content"], chat.PINNED_ON.strip())
        self.assertEqual(core.reply, "Done myself.")

    def test_every_few_actions_the_delegator_may_give_the_next_step_to_another_expert(self):
        decisions = [chat.routing.Decision("programming", 0.9, chat.routing.MODEL),
                     chat.routing.Decision("writing", 0.8, chat.routing.MODEL)]
        asked = []

        def route(core, request):
            asked.append(request)
            return decisions.pop(0)
        rounds = ([said("READ: f%d.txt" % i) for i in range(chat.CHECKPOINT_EVERY)]
                  + [said("HANDOFF: document what the files do"), said("Documented.")])
        original = chat.routing.route
        chat.routing.route = route
        try:
            core = run(ScriptedCore(rounds))
        finally:
            chat.routing.route = original
        # The checkpoint asked, out of sight, and the step was routed as a task.
        self.assertEqual(len(core.quiet), 1)
        self.assertIn(chat.NEXT_STEP, core.quiet[0][-1]["content"])
        self.assertEqual(asked[1]["prompt"], "document what the files do")
        self.assertTrue(asked[1]["tasks"])
        self.assertEqual(core.routes, ["programming", "writing"])
        self.assertIn("Writing takes over: document what the files do", core.actions)
        # The new expert is told what it is taking over; nothing of the
        # checkpoint reached the reply.
        self.assertTrue(core.systems[-1].endswith(
            chat.TAKES_OVER.format("Programming", "document what the files do")))
        self.assertNotIn("HANDOFF", core.reply)
        self.assertEqual(core.reply, "Documented.")
        self.assertNotIn("You said the next step", core.sent[-1][-1]["content"])

    def test_the_checkpoint_keeps_the_expert_the_delegator_keeps(self):
        decisions = [chat.routing.Decision("programming", 0.9, chat.routing.MODEL)] * 2

        def route(core, request):
            return decisions.pop(0)
        rounds = ([said("READ: f%d.txt" % i) for i in range(chat.CHECKPOINT_EVERY)]
                  + [said("HANDOFF: keep reading"), said("Read them all.")])
        original = chat.routing.route
        chat.routing.route = route
        try:
            core = run(ScriptedCore(rounds))
        finally:
            chat.routing.route = original
        self.assertEqual(core.routes, ["programming"])
        self.assertEqual(core.loads, 1)
        self.assertEqual(core.reply, "Read them all.")
        # And is told what it had said the next step was.
        self.assertTrue(core.sent[-1][-1]["content"].endswith(chat.NEXT_UP.format("keep reading")))

    def routed(self, decisions, rounds, **extra):
        """A turn with the delegator's decisions scripted, and writes that
        say which file they changed."""
        def route(core, request):
            return decisions.pop(0)
        core = ScriptedCore(rounds, auto_edits=True)
        original = core.call

        def call(method, params=None):
            out = original(method, params)
            if method == "turn.tool" and params["call"]["kind"] in ("write", "edit"):
                out = dict(out, changed=[params["call"]["argument"]])
            return out
        core.call = call
        before = chat.routing.route
        chat.routing.route = route
        try:
            run(core, **extra)
        finally:
            chat.routing.route = before
        return core

    def test_a_finished_piece_of_work_lets_the_delegator_give_the_next_one_to_another_expert(self):
        Decision, MODEL = chat.routing.Decision, chat.routing.MODEL
        core = self.routed([Decision("programming", 0.61, MODEL), Decision("writing", 0.9, MODEL)],
                           [said("WRITE: index.html\n```\n<p>leaves</p>\n```"),
                            said("HANDOFF: write a README explaining the haiku's imagery"),
                            said("WRITE: README.md\n```\n# Imagery\n```"), said("A page, and a README about it.")])
        # Asked right after the page was written, not six actions later.
        self.assertEqual(len(core.quiet), 1)
        self.assertEqual(core.routes, ["programming", "writing"])
        self.assertIn("Writing takes over: write a README explaining the haiku's imagery", core.actions)
        self.assertEqual(core.ran, [("write", "index.html"), ("write", "README.md")])
        self.assertEqual(core.reply, "A page, and a README about it.")

    def test_the_checkpoint_asks_for_its_one_line_without_the_thinking(self):
        # A reasoning model spent all 256 of its tokens on thinking about it,
        # and no step ever came back for the delegator to route.
        Decision, MODEL = chat.routing.Decision, chat.routing.MODEL
        core = self.routed([Decision("programming", 0.61, MODEL), Decision("writing", 0.9, MODEL)],
                           [said("WRITE: index.html\n```\n<p>leaves</p>\n```"),
                            said("HANDOFF: write a README"),
                            said("WRITE: README.md\n```\n# Imagery\n```"), said("Done.")])
        asked = [p for p in core.round_params if p.get("quiet")]
        self.assertEqual(len(asked), 1)
        self.assertTrue(asked[0]["quick"])
        self.assertFalse(any(p.get("quick") for p in core.round_params if not p.get("quiet")))

    def test_all_done_at_a_checkpoint_goes_to_nobody(self):
        Decision, MODEL = chat.routing.Decision, chat.routing.MODEL
        core = self.routed([Decision("programming", 0.9, MODEL), Decision("writing", 0.95, MODEL)],
                           [said("WRITE: a.py\n```\nx\n```"), said("HANDOFF: DONE."), said("Made it.")])
        self.assertEqual(core.routes, ["programming"])
        self.assertEqual(core.reply, "Made it.")
        self.assertNotIn("You said the next step", core.sent[-1][-1]["content"])

    def test_a_step_that_says_there_is_none_is_read_as_that(self):
        for step in ("DONE", "Done.", "All done", "Task completed: a and b", "Nothing left", "No further steps",
                     "The monthly summary page has been added and NOTE.md written", "Everything is finished"):
            self.assertTrue(chat.nothing_left(step), step)
        for step in ("write the README", "Create poem.txt with a short autumn poem", "Add tests for the parser",
                     "Finish the chart", "Complete the form validation", "document what the files do"):
            self.assertFalse(chat.nothing_left(step), step)

    def test_a_checkpoint_that_says_the_work_is_finished_keeps_the_expert(self):
        Decision, MODEL = chat.routing.Decision, chat.routing.MODEL
        core = self.routed([Decision("programming", 0.9, MODEL), Decision("writing", 0.95, MODEL)],
                           [said("WRITE: a.py\n```\nx\n```"), said("HANDOFF: The file has been written."),
                            said("Made it.")])
        self.assertEqual(core.routes, ["programming"])
        self.assertEqual(core.reply, "Made it.")

    def test_handing_on_that_it_is_all_done_finishes(self):
        core = run(ScriptedCore([said("READ: a.txt"), said("HANDOFF: DONE")]))
        self.assertEqual(core.routes, ["programming"])
        self.assertNotIn("DONE", core.reply)
        self.assertEqual(core.ended["state"], "finished")

    def test_one_stray_word_beside_a_call_stays_off_the_reply(self):
        core = run(ScriptedCore([calling("read_file", "comment?", path="a.txt"), said("It says hello.")],
                                seat={"native": True, "tools": "\n\nT", "text_tools": "\n\nV"}))
        self.assertEqual(core.ran, [("read", "a.txt")])
        self.assertEqual(core.reply, "It says hello.")

    def test_what_gpt_oss_writes_beside_a_call_stays_off_the_reply(self):
        seat = {"native": True, "tools": "\n\nT", "text_tools": "\n\nV", "takes_effort": True}
        core = run(ScriptedCore([calling("read_file", "We also need to look. Let's read it again.", path="a.txt"),
                                 said("It says hello.")], seat=seat))
        self.assertEqual(core.reply, "It says hello.")

    def test_a_check_that_changed_nothing_is_not_asked_a_second_time(self):
        core = saying_what_changed(ScriptedCore([said("WRITE: a.txt\n```\nb\n```"), said("Wrote it."),
                                                 said("READ: a.txt"), said("It is right."),
                                                 said("(out of script)")], auto_edits=True))
        run(core, prompt="Write a.txt.")
        asked = [m for m in core.quiet[-1] if m["content"].startswith("Before you finish")]
        self.assertEqual(len(asked), 1)
        self.assertEqual(len(core.rounds), 1)
        self.assertIn("It is right.", core.reply)

    def test_a_model_that_thinks_too_long_is_asked_again_and_gets_on_with_it(self):
        core = ScriptedCore([said("READ: a.txt"), said("", reasoning="r" * 20000, overthought=True),
                             said("WRITE: a.txt\n```\nb\n```"), said("Changed it."), said("DONE")],
                            auto_edits=True)
        run(core, prompt="Change a.txt to say b.")
        self.assertEqual(core.ran, [("read", "a.txt"), ("write", "a.txt")])
        self.assertEqual(core.reply, "Changed it.")
        # Free to think before its first action, held to it after, and the
        # one round after the long one is told to get on with it.
        self.assertEqual(core.round_params[0]["think_most"], 0)
        self.assertEqual(core.round_params[1]["think_most"], chat.THINK_MOST)
        self.assertEqual([bool(p["rush"]) for p in core.round_params[:4]], [False, False, True, False])

    def test_thinking_twice_too_long_does_not_go_round(self):
        long = said("", reasoning="r" * 20000, overthought=True)
        core = ScriptedCore([said("READ: a.txt"), long, long, said("Nothing to change."), said("DONE")])
        run(core, prompt="Fix a.txt if it needs it.")
        self.assertEqual(core.reply, "Nothing to change.")

    def test_a_question_may_think_as_long_as_it_needs(self):
        core = run(ScriptedCore([said("READ: notes.txt"), said("It says hello.")]))
        self.assertEqual({p["think_most"] for p in core.round_params}, {0})

    def test_node_on_a_script_for_a_web_page_is_not_a_failure_to_fix(self):
        call = {"kind": "run", "argument": "node app.js"}
        broke = {"ok": False, "output": "app.js:44\nReferenceError: document is not defined\n"}
        self.assertTrue(chat.steps.needs_a_page(call, broke))
        self.assertIn("web page", chat.steps.read_hint(call, broke))
        self.assertFalse(chat.steps.needs_a_page(call, {"ok": False, "output": "SyntaxError: bad"}))
        self.assertFalse(chat.steps.needs_a_page({"kind": "run", "argument": "pytest"}, broke))
        self.assertFalse(chat.steps.needs_a_page(call, dict(broke, ok=True)))

    def test_a_takeover_whose_provider_cannot_be_asked_goes_back_and_is_not_tried_again(self):
        Decision, MODEL = chat.routing.Decision, chat.routing.MODEL
        core = self.routed([Decision("programming", 0.9, MODEL), Decision("writing", 0.9, MODEL)],
                           [said("WRITE: a.py\n```\nx\n```"), said("HANDOFF: write the docs"),
                            said("", error="the key was refused"),
                            said("WRITE: README.md\n```\nIt is x.\n```"), said("Both are done.")])
        self.assertEqual(core.routes, ["programming", "writing", "programming"])
        self.assertIn("Writing could not answer, so Programming takes this", core.actions)
        self.assertEqual(core.ran, [("write", "a.py"), ("write", "README.md")])
        self.assertEqual(core.ended["state"], "finished")
        self.assertEqual(core.reply, "Both are done.")
        # One checkpoint: with nobody else left to go to, the second new file asks nothing.
        self.assertEqual(len(core.quiet), 1)

    def test_a_handoff_that_falls_through_is_told_to_carry_on_not_to_take_over_from_itself(self):
        Decision, MODEL = chat.routing.Decision, chat.routing.MODEL
        core = self.routed([Decision("programming", 0.9, MODEL), Decision("writing", 0.9, MODEL)],
                           [said("HANDOFF: write the docs"), said("", error="no network"), said("Here they are.")])
        self.assertEqual(core.sent[1][-1]["content"], chat.TAKES_OVER.format("Programming", "write the docs").strip())
        self.assertEqual(core.sent[2][-1]["content"], chat.CARRY_ON.format("write the docs").strip())
        self.assertEqual(core.reply, "Here they are.")

    def test_a_checkpoint_the_delegator_is_unsure_of_keeps_the_expert(self):
        Decision, MODEL = chat.routing.Decision, chat.routing.MODEL
        core = self.routed([Decision("programming", 0.9, MODEL), Decision("writing", 0.6, MODEL)],
                           [said("WRITE: a.py\n```\nx\n```"), said("HANDOFF: write the docs"),
                            said("Done.")])
        self.assertEqual(core.routes, ["programming"])
        self.assertEqual(core.loads, 1)

    def test_an_edit_and_test_loop_on_one_file_is_not_asked_its_next_step_each_time(self):
        Decision, MODEL = chat.routing.Decision, chat.routing.MODEL
        rounds = [said("WRITE: a.py\n```\nx\n```"), said("HANDOFF: test it"),
                  said("RUN: pytest"), said("EDIT: a.py\n<<<<<<< SEARCH\nx\n=======\ny\n>>>>>>> REPLACE"),
                  said("RUN: pytest"), said("EDIT: a.py\n<<<<<<< SEARCH\ny\n=======\nz\n>>>>>>> REPLACE"),
                  said("It passes.")]
        core = self.routed([Decision("programming", 0.9, MODEL)] * 2, rounds)
        # Once, for the new file; the edits to it are the same piece of work.
        self.assertEqual(len(core.quiet), 1)
        self.assertEqual(core.reply, "It passes.")

    def test_without_a_delegator_there_is_no_checkpoint(self):
        rounds = [said("READ: f%d.txt" % i) for i in range(chat.CHECKPOINT_EVERY + 1)] + [said("Read.")]
        core = run(ScriptedCore(rounds))
        self.assertEqual(core.quiet, [])
        self.assertEqual(core.reply, "Read.")

    def test_a_run_of_actions_going_round_is_told_so_and_a_second_answers_with_no_tools(self):
        going = [said("RUN: make" if i % 2 == 0 else "RUN: make test") for i in range(16)]
        core = run(ScriptedCore(going + [said("It will not build, because of the missing header.")]))
        self.assertEqual(len(core.ran), 16)
        self.assertTrue(core.sent[8][-1]["content"].endswith(chat.CYCLING))
        self.assertTrue(core.sent[16][-1]["content"].endswith(chat.ALREADY_DONE))
        # The last round is offered no tools.
        self.assertEqual(core.systems[16], "You are helpful." + chat.MARKDOWN)
        self.assertFalse(core.offered[16])
        self.assertEqual(core.reply, "It will not build, because of the missing header.")

    def test_undoing_and_redoing_one_edit_is_told_so_and_then_ended(self):
        # What a small expert did sixty times over: one version of a file, the
        # other, and the first again. Each is a change, and none is progress.
        with tempfile.TemporaryDirectory() as root:
            flips = [said("WRITE: a.py\n```\n%s\n```" % ("x" if i % 2 == 0 else "y")) for i in range(12)]
            core = run(InAFolder(root, flips[:6] + [said("It prints x or y.")]), root=root)
            # x and y are new. x again, and y again: twice running, so it is told;
            # and twice more ends it, long before its actions run out.
            self.assertTrue(core.sent[4][-1]["content"].endswith(chat.BACK_AND_FORTH.format("a.py")))
            self.assertTrue(core.sent[6][-1]["content"].endswith(chat.ALREADY_DONE))
            self.assertEqual(len(core.ran), 6)
            self.assertFalse(core.offered[6])
            self.assertEqual(core.reply, "It prints x or y.")

    def test_an_approach_taken_back_out_before_another_is_not_going_round(self):
        with tempfile.TemporaryDirectory() as root:
            def put(text):
                with open(os.path.join(root, "a.py"), "w") as file:
                    file.write(text)
            states = chat.steps.States(root)
            found = []
            for text in ("base", "one", "base", "two", "base", "three"):
                put(text)
                found.append(states.changed(["a.py"]))
            self.assertEqual(found, [0, 0, 1, 0, 1, 0])
            # Nothing changed says nothing about it, and a file that is not
            # there to be read is not one that has been seen.
            self.assertEqual(states.changed([]), 0)
            self.assertEqual(states.changed(["gone.py"]), 0)
            self.assertEqual(states.changed(["gone.py"]), 0)

    def test_a_reply_that_nearly_called_a_tool_is_told_what_was_wrong(self):
        core = run(ScriptedCore([said("WRITE index.html"), said("WRITE: index.html\n```\nx\n```"),
                                 said("Made it.")], auto_edits=True))
        self.assertEqual(core.sent[1][-1]["content"], chat.steps.nudge_for({"attempted": "write"}))
        self.assertEqual(core.ran, [("write", "index.html")])
        self.assertEqual(core.reply, "Made it.")

    def test_a_call_after_a_sentence_on_its_line_is_told_to_start_a_line(self):
        core = run(ScriptedCore([said("Here is the page. WRITE: index.html\n```\nx\n```"),
                                 said("WRITE: index.html\n```\nx\n```"), said("Made it.")],
                                auto_edits=True))
        nudge = core.sent[1][-1]["content"]
        self.assertEqual(nudge, chat.steps.nudge_for({"attempted": "write", "inline": True}))
        self.assertIn("WRITE has to start a line of its own", nudge)
        self.assertEqual(core.ran, [("write", "index.html")])
        self.assertEqual(core.reply, "Made it.")

    def test_an_answer_straight_after_a_failed_action_is_asked_to_face_it(self):
        core = ScriptedCore([said("WRITE: /index.html\n```\nx\n```"), said("I made the page."),
                             said("WRITE: index.html\n```\nx\n```"), said("Made index.html.")],
                            auto_edits=True)
        original = core.call

        def call(method, params=None):
            out = original(method, params)
            if method == "turn.tool" and params["call"]["argument"].startswith("/"):
                out = dict(out, ok=False, summary="/index.html is outside the project")
            return out
        core.call = call
        run(core)
        self.assertEqual(core.sent[2][-1]["content"],
                         chat.FAILED_LAST.format("/index.html is outside the project"))
        self.assertEqual(core.ran, [("write", "/index.html"), ("write", "index.html")])
        self.assertEqual(core.reply, "Made index.html.")
        # A question about a file that is not there is no reason to make one,
        # which "fix it" read as. Work that needs the file is.
        for prompt, told in (("When is the meeting? See notes.txt.", chat.LOOKED_LAST),
                             ("Make a page from notes.txt.", chat.FAILED_LAST)):
            gone = ScriptedCore([said("READ: notes.txt"), said("It is not there."), said("There is no notes.txt.")])
            looked = gone.call

            def not_there(method, params=None, looked=looked):
                out = looked(method, params)
                return dict(out, ok=False, summary="notes.txt does not exist") if method == "turn.tool" else out
            gone.call = not_there
            run(gone, prompt=prompt)
            self.assertEqual(gone.sent[2][-1]["content"], told.format("notes.txt does not exist"))
        # Only once: an answer after the nudge is the answer.
        once = ScriptedCore([said("RUN: make test"), said("Two tests fail."), said("They fail on the date.")])
        original_once = once.call

        def failing(method, params=None):
            out = original_once(method, params)
            if method == "turn.tool":
                out = dict(out, ok=False, summary="make test: 2 failed")
            return out
        once.call = failing
        run(once)
        self.assertEqual(once.reply, "They fail on the date.")

        # One that will say no more than that it is done has its answer back.
        for word in ("DONE", "DONE:", ""):
            stuck = Coming([said("RUN: make test"), said("Two tests fail."), *[said(word, output_tokens=3)] * 4],
                           {"run": {"ok": False, "summary": "make test: 2 failed"}})
            run(stuck)
            self.assertEqual(stuck.reply, "Two tests fail.", word)
            self.assertTrue(stuck.ended["remember"])
        # And one that says it before any answer is asked about the failure.
        first = run(Coming([said("RUN: make test"), said("DONE"), said("Two tests fail.")],
                           {"run": {"ok": False, "summary": "make test: 2 failed"}}))
        self.assertEqual(first.sent[2][-1]["content"], chat.FAILED_LAST.format("make test: 2 failed"))
        self.assertEqual(first.reply, "Two tests fail.")

    def test_a_write_the_length_limit_cut_off_is_not_written_and_is_asked_for_again(self):
        core = run(ScriptedCore([said("WRITE: README.md\n```\n# Haiku\nThe haiku is", hit_limit=True),
                                 said("WRITE: README.md\n```\n# Haiku\n```"), said("Written.")],
                                auto_edits=True))
        self.assertEqual(core.ran, [("write", "README.md")])
        self.assertEqual(core.sent[1][-1], {"role": "user", "content": chat.CUT_OFF})
        self.assertEqual(core.reply, "Written.")

    def test_a_reply_that_repeats_itself_is_stopped_and_asked_once_more(self):
        core = run(ScriptedCore([said("again again again", looped=True), said("Plainly, once.")]))
        self.assertTrue(core.systems[1].endswith(chat.REPEATED_ITSELF))
        self.assertEqual(core.reply, "Plainly, once.")
        twice = run(ScriptedCore([said("a a a", looped=True), said("b b b", looped=True)]))
        self.assertEqual(twice.ended["reply"], "(kept repeating itself and was stopped)")


class Searching(unittest.TestCase):
    def test_a_search_is_run_once_and_asked_again_is_refused(self):
        core = run(ScriptedCore([said("SEARCH: capital of France"), said("SEARCH: capital of France"),
                                 said("Paris.")]), web_search=True)
        self.assertEqual(core.searched, ["capital of France"])
        self.assertEqual(core.actions, ['searched "capital of France": 1 result from searxng'])
        self.assertEqual(core.sent[1][-1], {"role": "user", "content": "results for capital of France"})
        self.assertEqual(core.sent[2][-1]["content"],
                         'You have already searched for "capital of France" and been given the '
                         'results above.' + chat.LAST_SEARCH)
        self.assertEqual(core.reply, "Paris.")
        self.assertIn(("thinking", 'searching for "capital of France"'), core.moods)
        self.assertIn(("thinking", 'already searched for "capital of France"'), core.moods)
        # Asked for twice, it is told so and carries on with what it has: with
        # a folder open it still has its other tools.
        self.assertEqual(len(core.sent), 3)
        self.assertIn("TOOLS", core.systems[2])

    def test_the_last_search_says_so_and_a_turn_still_searching_is_asked_to_answer(self):
        core = run(ScriptedCore([said("SEARCH: one"), said("SEARCH: two"), said("SEARCH: three"),
                                 said("Nothing turned up.")],
                                seat={"workshop": False, "tools": ""}, results=0), web_search=True)
        self.assertEqual(core.actions, ['searched "one": nothing found for "one"',
                                        'searched "two": nothing found for "two"'])
        self.assertFalse(core.sent[1][-1]["content"].endswith(chat.LAST_SEARCH))
        self.assertTrue(core.sent[2][-1]["content"].endswith(chat.LAST_SEARCH))
        self.assertEqual(core.searched, ["one", "two"])
        self.assertEqual(core.sent[3][-1], {"role": "user", "content": "There are no searches left for this "
                                                                        "request." + chat.LAST_SEARCH})
        self.assertEqual(core.systems[3], "You are helpful." + chat.MARKDOWN)
        self.assertEqual(core.reply, "Nothing turned up.")
        self.assertNotIn("reply", core.ended)

    def test_a_turn_still_searching_with_no_tools_offered_says_why_it_stopped(self):
        core = run(ScriptedCore([said("SEARCH: one"), said("SEARCH: two"), said("SEARCH: three"),
                                 said("SEARCH: four")],
                                seat={"workshop": False, "tools": ""}, results=0), web_search=True)
        self.assertEqual(len(core.sent), 4)
        self.assertEqual(core.ended["reply"], '(kept searching instead of answering. Raise "Searches '
                                              'per prompt" in Settings, Tools)')

    def test_many_results_are_counted_in_the_plural(self):
        core = run(ScriptedCore([said("SEARCH: x"), said("Done.")], results=3), web_search=True)
        self.assertEqual(core.actions, ['searched "x": 3 results from searxng'])


class Ending(unittest.TestCase):
    def test_a_provider_that_failed_fails_the_turn_with_its_reason(self):
        core = run(ScriptedCore([said("", error="Scripted is having trouble (HTTP 500)")]), pinned="programming")
        self.assertEqual(core.ended["state"], "failed")
        self.assertEqual(core.ended["reason"], "Scripted is having trouble (HTTP 500)")
        self.assertEqual((core.ended["mood"], core.ended["status"]),
                         ("error", "Scripted is having trouble (HTTP 500)"))
        self.assertFalse(core.ended["remember"])

    def test_an_expert_whose_provider_cannot_be_asked_is_passed_over_for_the_next_best(self):
        core = run(ScriptedCore([said("", error="the key was refused"), said("Answered by the other one.")]),
                   prompt="write some python")
        self.assertEqual(core.routes, ["programming", "writing"])
        self.assertEqual(core.actions, ["Programming could not answer, so Writing takes this"])
        self.assertEqual(core.ended["state"], "finished")
        self.assertEqual(core.reply, "Answered by the other one.")
        # Nobody left who can: the reason of the one that was asked for.
        both = run(ScriptedCore([said("", error="the key was refused"), said("", error="no network")]),
                   prompt="write some python")
        self.assertEqual(both.routes, ["programming", "writing"])
        self.assertEqual(both.ended["state"], "failed")
        alone = run(ScriptedCore([said("", error="the key was refused")]), prompt="write some python",
                    seats={"programming": {"model": True}, "writing": {"model": False}})
        self.assertEqual((alone.ended["state"], alone.ended["reason"]), ("failed", "the key was refused"))
        # The next one's load, stopped by the person: canceled, not failed.
        stopped = ScriptedCore([said("", error="the key was refused")])
        stopped.refuse = {"writing": "stopped"}
        run(stopped, prompt="write some python")
        self.assertEqual(stopped.ended["state"], "canceled")
        # A refusal is an answer, and nobody else is asked for a different one.
        refused = run(ScriptedCore([said("Sure", error="declined", discard=True), said("never")]))
        self.assertEqual(refused.ended["reason"], "declined")

    def test_an_answer_cut_short_keeps_what_came_and_a_refusal_takes_it_back(self):
        cut = run(ScriptedCore([said("Half an ans", error="overloaded", notes=["another model answered"])]))
        self.assertEqual(cut.actions, ["another model answered", "cut short: overloaded"])
        self.assertEqual(cut.reply, "Half an ans")
        refused = run(ScriptedCore([said("Before.\nREAD: a.txt"),
                                    said("Sure, here", error="declined", discard=True)]))
        self.assertEqual(refused.reply, "Before.")
        # The prose before it stands, so the reason is said above it.
        self.assertEqual(refused.actions, ["read a.txt", "declined"])
        self.assertEqual(refused.ended["reason"], "declined")
        # Declined in the first round, the reason is the reply itself.
        first = run(ScriptedCore([said("Sure, here", error="declined", discard=True)]))
        self.assertEqual(first.actions, [])
        self.assertEqual(first.ended["reason"], "declined")

    def test_a_stopped_turn_ends_canceled_without_being_remembered(self):
        core = run(ScriptedCore([said("one two", canceled=True), said("never")]))
        self.assertEqual(len(core.sent), 1)
        self.assertEqual(core.ended["state"], "finished")
        self.assertEqual(core.ended["status"], "canceled")
        self.assertFalse(core.ended["remember"])
        self.assertNotIn("reply", core.ended)

    def test_a_core_that_fails_partway_ends_the_turn_with_the_reason(self):
        class Failing(ScriptedCore):
            def call(self, method, params=None):
                if method == "turn.tool":
                    raise rpc.CoreError("the disk went away")
                return super().call(method, params)
        core = run(Failing([said("READ: a.txt")]))
        self.assertEqual(core.ended["state"], "failed")
        self.assertEqual(core.ended["reason"], "the disk went away")


class Words(unittest.TestCase):
    def test_the_prose_before_a_call_is_kept_and_a_mention_of_the_verb_is_not_a_call(self):
        self.assertEqual(chat.prose_before_tool_call("I will fix it.\n\nWRITE: a.py\n```\n```", "write"),
                         "I will fix it.")
        self.assertEqual(chat.prose_before_tool_call("Use WRITE: to save.\n  WRITE: a.py", "write"),
                         "Use WRITE: to save.")
        self.assertEqual(chat.prose_before_tool_call("READ: a.py", "read"), "")
        self.assertEqual(chat.prose_before_tool_call("Look.\nTOOL: fs/list", "tool"), "Look.")
        # Kept as the core always kept it: a call that names its shell is
        # not found by its bare verb, and a call with no line of its own
        # leaves nothing to keep.
        self.assertEqual(chat.prose_before_tool_call("Run it.\nRUN bash: ls", "run"), "")
        self.assertEqual(chat.prose_before_tool_call("Just prose.", "read"), "")
        # Claude Haiku 5.5 once put a lone <br> before its READ: nothing to keep.
        self.assertEqual(chat.prose_before_tool_call("<br>\nREAD: notes.txt", "read"), "")
        self.assertEqual(chat.prose_before_tool_call("<br/> <BR>\n\nREAD: notes.txt", "read"), "")
        self.assertEqual(chat.prose_before_tool_call("Line one<br>line two\nREAD: a.py", "read"),
                         "Line one<br>line two")

    def test_paragraphs_join_what_there_is(self):
        self.assertEqual(chat.paragraphs("", "b"), "b")
        self.assertEqual(chat.paragraphs("a", ""), "a")
        self.assertEqual(chat.paragraphs("a", "b"), "a\n\nb")

    def test_the_status_line_is_cut_at_a_character_not_through_one(self):
        self.assertEqual(chat.doing("read", "notes.txt"), "read notes.txt")
        long = chat.doing("run", "x" * 100)
        self.assertEqual(long, "run " + "x" * 60 + "…")
        self.assertEqual(len(long.encode("utf-8")), 64 + 3)
        wide = chat.doing("read", "é" * 40)
        self.assertTrue(wide.endswith("…"))
        self.assertLessEqual(len(wide[:-1].encode("utf-8")), 64)
        self.assertEqual(wide[:-1], "read " + "é" * 29)

    def test_the_actions_a_prompt_may_take(self):
        self.assertEqual(chat.actions_for({}), chat.ACTIONS)
        self.assertEqual(chat.actions_for({"actions": 25}), 25)
        self.assertEqual(chat.actions_for({"actions": 0}), chat.ACTIONS)
        self.assertEqual(chat.actions_for({"actions": "x"}), chat.ACTIONS)

    def test_the_turn_is_shown_its_last_few_messages_from_an_answer_of_its_own(self):
        log = [{"role": "assistant" if i % 2 == 0 else "user", "content": str(i)} for i in range(12)]
        start, shown = chat.window(log)
        self.assertEqual(start, 12 - chat.RECENT)
        self.assertEqual(shown[0]["role"], "assistant")
        self.assertEqual(chat.window(log[:5]), (0, log[:5]))
        self.assertEqual(chat.running_account([]), "")
        account = chat.running_account([{"summary": "read a.py"}, {"summary": "ran tests", "ok": False},
                                        {"summary": "wrote b.py", "changed": ["b.py"]}])
        self.assertIn("- read a.py\n- ran tests  (failed)\n- wrote b.py\n", account)
        self.assertTrue(account.endswith("Files changed: b.py\n"))

    def test_a_pinned_prompt_is_routed_as_it_was_typed(self):
        self.assertEqual(chat.routed_prompt("Q", "", ["a.md", "b.py"]), "Q\n\nAttached: a.md b.py")
        self.assertEqual(chat.routed_prompt("Q", "physics", ["a.md"]), "Q")
        self.assertEqual(chat.routed_prompt("Q", "", []), "Q")


if __name__ == "__main__":
    unittest.main()
