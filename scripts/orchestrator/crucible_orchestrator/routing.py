# SPDX-License-Identifier: MIT
"""Deciding which expert answers.

Two ways to decide, behind one function. The delegator model, which is the real
thing: it is asked to continue the conversation with each seat's name, and the
likeliest name wins. And keywords, which need no model at all -- for a roster
with no delegator, or a delegator that could not be loaded.

The model is the core's. This side writes the delegator's prompt, asks the core
to render it in the model's own chat format and to score the labels against it,
and does the arithmetic. Everything about *how* a route is chosen is here, so it
can be changed and measured without rebuilding anything; everything about the
weights stays where the weights are.

Measured with crucible-routebench in 1.0.0, with each order's prompt kept
between routes, LFM2.5-1.2B and LFM2.5-2.6B on an RTX 4070 and gpt-oss-20b
whole on an RTX 5060 Ti: on Crucible's 54-prompt benchmark, 49/54, 51/54 and
52/54; on the five seats of tools/routes/five-seats.json, 48/50, 49/50 and
50/50; and on tools/routes/steps.json, steps of work of the kind a prompt
hands on to another expert, routed the way a handoff routes them, 27/31, 27/31
and 30/31. Those were 19, 22 and 29 while a step was routed the way a question
is: both LFMs gave the "CSS styling" steps to Writing under every wording and
order until the seats' worked questions stopped being shown beside them (see
ModelRouter). The card matters to a close call: gpt-oss-20b given
12 of its 24 layers on the 4070 routed all 54 of the benchmark in 0.9.6. See
ModelRouter and Roster.orders for why three orders rather than one. LFM's
54-prompt score was 50 while its later labels were scored behind the ones
before them, which a cache it cannot cut back used to leave in place.
"""

import math
import os
import time

# Where a decision came from, by the names the session history stores.
MODEL = "router model"
KEYWORD = "keywords"
FALLBACK = "fallback"
PINNED = "pinned"

# How much of the delegator's measured lean to take out. With two worked
# examples per subject the benchmark no longer separates 0, 0.25 and 0.5 --
# all score 50/54 -- and a quarter is the one that held up best with one.
# Whether a tenth does better depends on the card more than on the
# delegator. Measured again in 0.9.6, on the steps of tools/routes/steps.json,
# gpt-oss-20b routed all 31 with it on an RTX 3060 against 28 with a
# quarter, and 29 against 30 on an RTX 4070; LFM2.5-1.2B, 48 of the 54
# against 49 on the 3060 and 50 against 49 on the 4070. A quarter stays.
CALIBRATION = 0.25

# And of the lean on the next step of a prompt, which is routed on the seats'
# descriptions alone (see ModelRouter): a tenth. On tools/routes/steps.json
# it routed 27 of the 31 steps with LFM2.5-1.2B, 27 with
# LFM2.5-2.6B and 30 with gpt-oss-20b, against 25, 25 and 30 with a quarter
# and 27, 26 and 30 with none (1.0.0).
TASK_CALIBRATION = 0.1

# What a question with no content looks like. Whatever the delegator answers to
# these is not about a question, because there is none: it is its prior.
CONTENT_FREE = ("N/A", "", "...")

# And a step with no content, worded as the steps of tools/routes/steps.json
# are (what it needs, then what it is), for crucible-routebench's "task-lean".
# A step of work is not a question, and the lean measured on questions need
# not be the one a delegator has on steps. Measured in 0.9.6, it changed none
# of LFM2.5-1.2B's scores.
CONTENT_FREE_TASK = "N/A: N/A"


class Decision:
    __slots__ = ("expert", "confidence", "source", "detail")

    def __init__(self, expert="", confidence=0.0, source=FALLBACK, detail=""):
        self.expert = expert
        self.confidence = confidence
        self.source = source
        self.detail = detail

    def to_json(self):
        return {"expert": self.expert, "confidence": self.confidence,
                "source": self.source, "detail": self.detail}


# --- the roster, and what the delegator is shown of it -------------------------


class Roster:
    """The seats, in the order the side menu draws them."""

    def __init__(self, experts):
        self.experts = [dict(e) for e in experts or []]

    def label(self, expert_id):
        """The name on the roster, or the id when it is not on it."""
        for expert in self.experts:
            if expert.get("id") == expert_id:
                return expert.get("name") or expert_id
        return expert_id

    def labels(self):
        # The name, not the tag. Worth 39 points on the benchmark: "PHIL" and
        # "PHYS" are two spellings sharing a first token; "Philosophy" and
        # "Physics" are things the model knows about.
        return [e.get("name", "") for e in self.experts]

    def ids(self):
        return [e.get("id", "") for e in self.experts]

    def orders(self, many=3, thirds=False):
        """The orders the seats are shown in, each scored and the scores averaged.

        One order is not enough. A delegator leans towards a seat for where it
        sits in the list as well as for what it is: gpt-oss-20b, shown five
        seats in one order, sent biology questions to Chemistry, fourth on the
        list, and scored 39/50; the same delegator shown three orders -- as
        listed, reversed, and rotated by half -- scored 49/50, and 54/54 on the
        nine-seat benchmark. LFM2.5-1.2B went from 45 to 49 of 50. Each order
        costs a forward pass, which is the price of not trusting the first.

        Those three are not even on three seats: the first is shown last twice
        and the second never. LFM leans away from the seat shown last (on one
        CSS step Programming's score fell by 3.6 in log-probability from first
        to last) and gpt-oss towards it. `thirds`, for crucible-routebench's
        "thirds", turns the list a third of the way round each time instead,
        which shows three seats each first, between and last once. LFM scored
        50/54 and 48/50 with it, and 20/31 on the steps with and without
        Programming's examples, against 49, 48, 19 and 18. But gpt-oss sent two
        physics questions on the five seats to Chemistry with it, whatever the
        calibration from none to a half (48/50 against 49/50), so it is not the
        default.
        """
        n = len(self.experts)
        listed = list(range(n))
        if many <= 1 or n < 2:
            return [listed]
        if thirds:
            turns = sorted({k * n // 3 for k in range(3)})
            return [listed[turn:] + listed[:turn] for turn in turns]
        out = [listed, listed[::-1]]
        if many >= 3 and n > 2:
            out.append(listed[n // 2:] + listed[:n // 2])
        return out

    def system_prompt(self, order=None, requests=False):
        # Routable seats only, and never a way to decline: a closing line
        # naming a catch-all was answered for almost everything (16%). Asked
        # for the subject's name, which is what is scored; the tag stays beside
        # it, where reading the list as a labeled menu is worth 6 points.
        # `requests`, for crucible-routebench's "requests", names what is
        # labeled a request: a step handed on is work to do, not a question.
        # With it LFM routed 20 of the 31 steps against 19, but 17 against 18
        # without Programming's examples (0.9.6).
        prompt = ("You label a %s with the one subject it belongs to.\n"
                  "Reply with only the subject's name.\n\n") % ("request" if requests else "question")
        for i in order if order is not None else range(len(self.experts)):
            e = self.experts[i]
            prompt += "%s  %s: %s\n" % (e.get("tag", ""), e.get("name", ""), e.get("blurb", ""))
        return prompt

    def asked(self, blurbs=False):
        """Each seat's worked questions: its examples, or when it has none and
        another seat has some, its own description.

        A seat whose name is never given as an answer loses to one whose name
        is. The starter seat has no examples, nor does a seat added before
        there was a delegator to write them, and LFM2.5-1.2B, routing for a
        Programming seat with none beside a Writing seat with two, sent eight
        of twelve requests to restyle a page to Writing, "make the header blue"
        among them. Asked about in its blurb, Programming took nine of the
        twelve, and every writing request was still Writing's. When no seat
        has examples there is nothing to even out, and the delegator reads the
        descriptions alone, as it always did.

        With `blurbs`, for crucible-routebench's "blurbs", every seat is asked
        about in its description first, examples or not. A small delegator
        goes by the worked turns far more than by the list above them (see
        ModelRouter.conversation), the examples a delegator writes are
        questions where a step handed on is work, and a description such as
        Programming's names the work: HTML and CSS, shell, tests. With it LFM
        routed 19 of the 31 steps with Programming's examples and 19 without
        them, against 19 and 18 (0.9.6), and every "CSS styling" step still
        went to Writing.
        """
        asked = [[q for q in e.get("examples") or [] if q] for e in self.experts]
        if blurbs:
            return [([e["blurb"]] if e.get("blurb") else []) + questions
                    for questions, e in zip(asked, self.experts)]
        if not any(asked):
            return asked
        return [questions or ([e["blurb"]] if e.get("blurb") else [])
                for questions, e in zip(asked, self.experts)]

    def examples(self, order=None, blurbs=False):
        # The answer to each is exactly a label and nothing more: an example
        # that showed anything else would teach the delegator to keep writing
        # past the string being scored.
        asked = self.asked(blurbs)
        pairs = []
        for i in order if order is not None else range(len(self.experts)):
            for question in asked[i]:
                pairs.append((question, self.experts[i].get("name", "")))
        return pairs


def answer_prefix(rendered):
    """What must follow the assistant header before a label is the next token.

    Harmony (gpt-oss) opens the assistant's turn with a channel marker, so the
    header is followed by `<|channel|>` and never by a word. Nine names scored
    there are nine things that cannot happen: measured, gpt-oss as delegator
    scored 13% and put 52 of 54 prompts in one seat. With the header completed
    it reads the question instead.
    """
    if rendered.endswith("<|start|>assistant"):
        return "<|channel|>final<|message|>"
    return ""


# --- keywords ----------------------------------------------------------------


def _ascii_lower(text):
    return "".join(chr(ord(c) + 32) if "A" <= c <= "Z" else c for c in text)


def _is_word_char(c):
    return (c.isascii() and c.isalnum()) or c in "+#_"


def _count_whole_words(haystack, needle):
    """Whole-word matches only. Substrings send "function" to Chemistry, on "ion"."""
    if not needle:
        return 0
    found = 0
    pos = haystack.find(needle)
    while pos != -1:
        after = pos + len(needle)
        left_ok = pos == 0 or not _is_word_char(haystack[pos - 1])
        right_ok = after >= len(haystack) or not _is_word_char(haystack[after])
        if left_ok and right_ok:
            found += 1
        pos = haystack.find(needle, pos + 1)
    return found


def keyword_route(prompt, roster):
    haystack = _ascii_lower(prompt)
    scores = []
    for e in roster.experts:
        score = 0
        for word in e.get("keywords") or []:
            if word:
                score += _count_whole_words(haystack, _ascii_lower(word))
        scores.append(score)
    total = sum(scores)

    if not scores:
        return Decision(detail="no experts configured")
    best_score = max(scores)
    if best_score == 0:
        # Nothing matched, so nobody decided. The policy says where that goes.
        return Decision(detail="no expert keywords matched")
    best = scores.index(best_score)
    # This seat's share of all the matches: a prompt that hits three fields
    # at once reports the ambiguity. Never above 0.95 -- keywords are not proof.
    confidence = min(0.95, best_score / total) if total > 0 else 0.30
    return Decision(roster.experts[best].get("id", ""), confidence, KEYWORD,
                    "%d keyword match%s" % (best_score, "" if best_score == 1 else "es"))


# --- the delegator -------------------------------------------------------------


class ModelRouter:
    """Asks the delegator, through the core, which seat a prompt belongs to."""

    # The measured lean of a delegator, by the file and the prompt it was
    # measured with. A few forward passes is nothing once, and a third of the
    # work again on every prompt when the delegator is loaded and freed for
    # each one; it depends on neither the load nor the question.
    _bias = {}

    # What every question's prompt in an order starts with, by the file and
    # the prompt it was rendered from. See prefix.
    _prefix = {}

    # The life of the delegator that last read each of those, by the same key:
    # see delegator.ready, which says which one is there. One loaded with
    # nothing kept has them all to read again. See warm.
    _read = {}

    def __init__(self, core, roster, delegator_path, calibration=CALIBRATION, method="", tasks=False, life=0):
        self.core = core
        self.roster = roster
        self.path = delegator_path
        self.life = life
        self.calibration = calibration
        self.labels = roster.labels()
        # Ways of routing for crucible-routebench to compare with this one,
        # any of them at once, comma-separated: "single" scores the one order,
        # "thirds" turns it by thirds (Roster.orders), "blurbs" asks about
        # every seat in its description too (Roster.asked), "requests" names
        # what is labeled a request (Roster.system_prompt), "task-lean"
        # measures the lean on a step as well (CONTENT_FREE_TASK), and
        # "worked" shows a step the worked questions too.
        methods = set((method or "").split(","))
        self.orders = roster.orders(1 if "single" in methods else 3, thirds="thirds" in methods)
        self.blurbs = "blurbs" in methods
        self.requests = "requests" in methods
        self.content_free = CONTENT_FREE + ((CONTENT_FREE_TASK,) if "task-lean" in methods else ())
        # The next step of a prompt, handed on to whoever fits it, is routed
        # on what each seat says it does, with no worked questions. Those are
        # questions where a step is work to do ("CSS styling: Style the app"),
        # and a small delegator goes by them far more than by the list above
        # them (see conversation). Shown them, both LFMs gave the "CSS
        # styling" steps of tools/routes/steps.json to Writing under every
        # wording and order; shown the descriptions alone, where Programming's
        # names HTML and CSS, LFM2.5-1.2B gave every one of them to
        # Programming. LFM2.5-1.2B then routed 27 of the 31 steps against 19,
        # LFM2.5-2.6B 27 against 22, and gpt-oss-20b 30 against 29, at
        # TASK_CALIBRATION (1.0.0).
        self.worked = not tasks or "worked" in methods
        self.tasks = tasks

    def shown(self, order):
        """The instructions and the worked examples, in `order`."""
        return (self.roster.system_prompt(order, self.requests),
                tuple(self.roster.examples(order, self.blurbs)) if self.worked else ())

    def conversation(self, question, order):
        # The worked examples as real turns: pasted into the system prompt
        # instead, the 1.2B delegator scored 42% against 74%.
        system, examples = self.shown(order)
        messages = [{"role": "system", "content": system}]
        for example, answer in examples:
            messages.append({"role": "user", "content": example})
            messages.append({"role": "assistant", "content": answer})
        messages.append({"role": "user", "content": question})
        rendered = self.core.call("delegator.format", {"messages": messages})["text"]
        return rendered + answer_prefix(rendered)

    def prefix(self, order):
        """The part of an order's prompt that every question shares.

        The instructions and the worked examples, up to where the question
        goes. The core keeps it read between routes, so a route reads the
        question three times instead of the whole roster: on an RTX 3060 a
        gpt-oss-20b route went from 1.8 s to 0.4 s, with the core scoring a
        roster's labels at once besides.
        """
        key = (self.path,) + self.shown(order)
        if key not in ModelRouter._prefix:
            # Rendered around two different questions, what the two have in
            # common is all that comes before the question, in whatever shape
            # the model's chat format gives it.
            rendered = [self.conversation(question, order) for question in ("a", "b")]
            ModelRouter._prefix[key] = os.path.commonprefix(rendered)
        return ModelRouter._prefix[key]

    def score(self, question, order, cancelable=True):
        """Raw label scores for one question, or None when it could not be scored."""
        reply = self.core.call("delegator.score",
                               {"prompt": self.conversation(question, order), "labels": self.labels,
                                "prefix": self.prefix(order), "cancelable": cancelable, "step": self.tasks})
        scores = reply.get("scores") or []
        if reply.get("canceled"):
            return "canceled"
        if len(scores) != len(self.labels) or scores[0] is None:
            return None
        ModelRouter._read[(self.path,) + self.shown(order)] = self.life
        return [float(s) for s in scores]

    def bias(self, order, cancelable=False):
        """The delegator's lean in one order. A route's is not stopped by Stop:
        a lean half measured is a wrong one. None for a warm-up's that was."""
        key = (self.path,) + self.shown(order) + (tuple(self.labels), self.content_free)
        if key not in ModelRouter._bias:
            total = [0.0] * len(self.labels)
            measured = 0
            for question in self.content_free:
                scores = self.score(question, order, cancelable=cancelable)
                if scores == "canceled":
                    return None
                if not isinstance(scores, list):
                    continue
                total = [t + s for t, s in zip(total, scores)]
                measured += 1
            # Uncalibrated is better than wrong.
            ModelRouter._bias[key] = [t / measured for t in total] if measured else [0.0] * len(total)
        return ModelRouter._bias[key]

    def warm(self):
        """Have the delegator read what every question starts with and measure
        its lean, before there is a question. False when it was stopped, with
        what it had read kept."""
        for order in self.orders:
            if self.bias(order, cancelable=True) is None:
                return False
            # Measured by a delegator since let go, which left this one nothing.
            if (ModelRouter._read.get((self.path,) + self.shown(order)) != self.life
                    and self.score(self.content_free[0], order) == "canceled"):
                return False
        return True

    def adjusted(self, prompt):
        """Scores less a share of the lean, averaged over the orders; or why there are none."""
        total = [0.0] * len(self.labels)
        for order in self.orders:
            bias = self.bias(order)
            scores = self.score(prompt, order)
            if not isinstance(scores, list):
                return scores
            total = [t + s - self.calibration * b for t, s, b in zip(total, scores, bias)]
        return [t / len(self.orders) for t in total]

    def route(self, prompt):
        if not self.labels:
            return Decision(detail="no experts on the roster")
        for order in self.orders:
            self.bias(order)

        started = time.monotonic()
        adjusted = self.adjusted(prompt)
        elapsed = int((time.monotonic() - started) * 1000)
        if adjusted == "canceled":
            return Decision(detail="routing canceled")
        if adjusted is None:
            # A decode failure, or a context too small for the prompt.
            decision = keyword_route(prompt, self.roster)
            decision.detail = "delegator could not be scored, used keywords"
            return decision

        highest = max(adjusted)
        best = adjusted.index(highest)
        total = sum(math.exp(s - highest) for s in adjusted)
        confidence = min(1.0, max(0.0, 1.0 / total)) if total > 0 else 0.0
        return Decision(self.roster.ids()[best], confidence, MODEL, "%dms" % elapsed)


# --- what to do about it ---------------------------------------------------------


def apply_policy(decision, roster, seats, routing):
    """Decide what happens when the chosen seat cannot answer, or was a coin flip.

    `seats` says, for each expert id, whether it has a model behind it.
    """
    def has_model(expert_id):
        return bool(expert_id) and bool((seats.get(expert_id) or {}).get("model"))

    chosen_default = (routing or {}).get("default_expert") or ""
    backstop = chosen_default if has_model(chosen_default) else ""
    floor = float((routing or {}).get("min_confidence") or 0.0)

    # Unsure is treated as undecided and sent to the default expert. A pin
    # skips this: the user decided, not the model. With no default, the
    # delegator's best guess stands and the detail records the doubt.
    if decision.source == MODEL and floor > 0.0 and decision.confidence < floor:
        wanted = roster.label(decision.expert)
        doubt = "undecided (%s at %d%%)" % (wanted, int(decision.confidence * 100))
        if backstop and backstop != decision.expert:
            decision.detail = doubt + "; used " + roster.label(backstop)
            decision.expert = backstop
            decision.source = FALLBACK
            return decision
        decision.detail = doubt if not decision.detail else doubt + "; " + decision.detail

    if has_model(decision.expert):
        return decision

    # The chosen seat has no model -- or nothing was chosen at all, which is
    # what keywords give a prompt that has none of them.
    missed = ("no expert was named" if not decision.expert
              else roster.label(decision.expert) + " has no model")
    if backstop:
        decision.expert = backstop
        decision.source = FALLBACK
        decision.detail = missed + "; used " + roster.label(backstop)
        return decision

    # Any filled seat rather than failing, said plainly: the wrong specialist's
    # answer is worth more than a refusal, as long as the transcript admits it.
    available = [i for i in roster.ids() if has_model(i)]
    if not available:
        decision.detail = "no experts have a model"
        return decision
    decision.expert = available[0]
    decision.source = FALLBACK
    decision.detail = missed + "; used " + roster.label(decision.expert)
    return decision


def let_go(core):
    """Close what delegator.ready opened. Between the two the core does not
    free the delegator for anybody else, so every ready is followed by this,
    whatever happened in between."""
    try:
        core.call("delegator.done")
    except Exception:   # the core is going away; there is nothing to close
        pass


def router_for(core, roster, ready, request):
    """The delegator's router for a request. One with "tasks" set is the next
    step of a prompt, handed on, and is routed on the seats' descriptions with
    a tenth of the lean taken out (see ModelRouter); a "calibration" in the
    request is used either way."""
    tasks = bool(request.get("tasks"))
    calibration = float(request.get("calibration", TASK_CALIBRATION if tasks else CALIBRATION))
    return ModelRouter(core, roster, ready.get("path", ""), calibration, request.get("method", ""), tasks,
                       ready.get("life", 0))


def route(core, request):
    """The whole decision, from a request the core sends: see `handle_route`."""
    roster = Roster(request.get("roster"))
    seats = request.get("seats") or {}
    routing = request.get("routing") or {}
    prompt = request.get("prompt") or ""

    pinned = request.get("pinned") or ""
    if pinned:
        # A pinned route needs no delegator at all, so with the delegator set
        # to load on demand a pinned prompt costs nothing to route.
        decision = Decision(pinned, 1.0, PINNED, "pinned by slash command")
        return apply_policy(decision, roster, seats, routing)

    ready = core.call("delegator.ready") or {}
    try:
        if ready.get("available"):
            try:
                decision = router_for(core, roster, ready, request).route(prompt)
            except Exception as error:   # the delegator could not be had after all
                decision = keyword_route(prompt, roster)
                decision.detail = "delegator failed (" + str(error) + "), used keywords"
        else:
            decision = keyword_route(prompt, roster)
    finally:
        let_go(core)
    return apply_policy(decision, roster, seats, routing)


def warm(core, request):
    """Have the delegator read what a route starts with while nobody waits on
    one. Read cold, the roster is most of the first route on a processor: with
    five seats LFM2.5-1.2B took 2.4 s over it on a 14700K, and a quarter of a
    second over any later one.

    A question's prompts first, then those of a step handed on, when there are
    two seats to hand one between. False when the core stopped it, for something
    that could not wait. It never loads the delegator."""
    roster = Roster(request.get("roster"))
    filled = [seat for seat in (request.get("seats") or {}).values() if (seat or {}).get("model")]
    if not filled:
        return True   # nobody to route to
    ready = core.call("delegator.ready", {"load": False}) or {}
    try:
        if not ready.get("available"):
            return True
        return all(router_for(core, roster, ready, dict(request, tasks=tasks)).warm()
                   for tasks in ((False, True) if len(filled) > 1 else (False,)))
    finally:
        let_go(core)


def explain(core, request):
    """The arithmetic behind one decision, for crucible-routebench --explain:
    the only way to tell a delegator that dislikes a subject from a calibration
    that is taking it away."""
    roster = Roster(request.get("roster"))
    ready = core.call("delegator.ready") or {}
    try:
        if not ready.get("available"):
            raise ValueError("there is no delegator to explain")
        router = router_for(core, roster, ready, request)
        order = router.orders[0]
        bias = router.bias(order)
        raw = router.score(request.get("prompt") or "", order, cancelable=False)
    finally:
        let_go(core)
    if not isinstance(raw, list):
        raise ValueError("the delegator could not score that prompt")
    return {"labels": router.labels, "raw": raw, "bias": bias,
            "calibrated": [s - router.calibration * b for s, b in zip(raw, bias)]}
