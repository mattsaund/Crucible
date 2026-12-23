# SPDX-License-Identifier: MIT
"""An OpenVINO model, asked the way Crucible asks every other runtime.

OpenVINO is Intel's, for its graphics and for any x86 processor. It comes as
a library without a server, so this is one, for one model and one person.
Crucible has it compiled in, writes it out, and starts it on the Python that
OpenVINO was installed for (command_openvino in src/runner/catalog.cpp).

    python serve.py --model FOLDER --port 8000 [--context 8192]
                    [--card "Intel(R) Arc(TM) B580 Graphics"] [--cache FOLDER]

The model is loaded first. Then it listens, on this machine alone: GET
/v1/models answers, and POST /v1/chat/completions does in OpenAI's shape,
streamed or whole. One reply is written at a time, and one that nobody is
left to read stops. What a load failed over is the last line of its output.

Without --card it runs on the processor. What the last prompts had in common
is kept read, so the next message of a chat does not read all of it again.
"""

from __future__ import annotations

import argparse
import json
import os
import random
import re
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


class Refused(Exception):
    """A request there can be no reply to, in words for whoever asked."""


# --- what a model says, and in which voice ------------------------------------

# "<|channel|>" and "<|end|>", which is how gpt-oss writes them, and
# "<|channel>" and "<channel|>", which is how Gemma does.
MARK = re.compile(r"<\|[a-z_]+\|?>|<[a-z_]+\|>")

# No mark is longer, so a "<" this far back is only a "<".
LONGEST_MARK = 24


class Voices:
    """Takes a reply apart into its thinking and its answer, for the models
    that tell the two apart by marks in the text. It is fed the text as it is
    written, a mark in pieces too, and gives back what there is to pass on:
    pairs of "reasoning" or "content" and the words."""

    def __init__(self):
        self.held = ""         # what may yet turn out to be a mark
        self.voice = "content"
        self.name = None       # the channel's name, while that is what is being written
        self.by_line = False   # Gemma's ends with the line, gpt-oss's with a mark

    def _say(self, words, out):
        if self.name is not None:
            self.name += words
            if not self.by_line or "\n" not in self.name:
                return
            _, words = self.name.split("\n", 1)
            self.name, self.voice = None, "reasoning"
        if words:
            out.append((self.voice, words))

    def feed(self, words, last=False):
        out = []
        self.held += words
        while (mark := MARK.search(self.held)) is not None:
            self._say(self.held[:mark.start()], out)
            self.held = self.held[mark.end():]
            if mark.group() in ("<|start|>", "<|channel|>", "<|channel>"):
                self.name, self.by_line = "", mark.group() == "<|channel>"
            elif mark.group() == "<|message|>":
                self.voice = "content" if (self.name or "").strip().startswith("final") else "reasoning"
                self.name = None
            elif mark.group() == "<channel|>":
                self.name, self.voice = None, "content"
            # Any other says that a turn is over, which its end does as well.
        at = self.held.rfind("<")
        if last or at < 0 or len(self.held) - at > LONGEST_MARK:
            at = len(self.held)
        self._say(self.held[:at], out)
        self.held = self.held[at:]
        return out


class Plain:
    """Everything as it is written. A model that thinks between <think> and
    </think> says so in words, and Crucible reads those itself."""

    def feed(self, words, last=False):
        return [("content", words)] if words else []


def marked(template):
    """Whether a chat template tells thinking and answer apart by marks."""
    return "<|channel|>" in template or "<|channel>" in template


# --- the model ------------------------------------------------------------------

def words_of(name):
    return set(re.findall(r"[a-z0-9]+", name.lower())) - {"r", "tm", "intel", "corporation", "graphics", "dgpu", "igpu"}


def device_for(card, devices):
    """What OpenVINO calls `card`, out of `devices`: pairs of its own name for
    one, "GPU.1", and the maker's. "CPU" without a card."""
    if not card:
        return "CPU"
    seen = [(len(words_of(full) & words_of(card)), device) for device, full in devices
            if device.startswith("GPU") and "intel" in full.lower()]
    if not seen:
        raise RuntimeError(f"OpenVINO does not see {card}. It needs Intel's driver for computing on it")
    best = max(count for count, _ in seen)
    return next(device for count, device in seen if count == best)


def reason(error):
    """What went wrong, in one line. OpenVINO's own errors begin with where in
    its source each was passed on."""
    lines = [line.strip() for line in str(error).splitlines()]
    telling = [line for line in lines if line and not re.match(r"Exception from |Check '|\[ ?(GPU|CPU) ?\]$", line)]
    said = telling[0] if telling else next((line for line in lines if line), "")
    return said or type(error).__name__


class Model:
    def __init__(self, folder, context, card="", cache=""):
        # OpenVINO tells Google Analytics each time it is imported, through a
        # package it does without when it is not there. Here it is not.
        sys.modules["openvino_telemetry"] = None
        import openvino
        import openvino_genai as genai

        core = openvino.Core()
        devices = [(name, str(core.get_property(name, "FULL_DEVICE_NAME"))) for name in core.available_devices]
        device = device_for(card, devices)

        scheduler = genai.SchedulerConfig()
        scheduler.enable_prefix_caching = True
        # Room for the context and no more. Its blocks are 16 tokens on a card
        # and 32 on the processor, and it works with a few of its own.
        scheduler.num_kv_blocks = context // (16 if device != "CPU" else 32) + 32
        options = {"scheduler_config": scheduler}
        if cache and device != "CPU":
            options["CACHE_DIR"] = cache   # what it compiled for the card

        self.genai = genai
        self.context = context
        self.sees = os.path.exists(os.path.join(folder, "openvino_language_model.xml"))
        self.pipeline = (genai.VLMPipeline if self.sees else genai.LLMPipeline)(folder, device, **options)
        self.tokenizer = self.pipeline.get_tokenizer()
        self.marked = marked(self.tokenizer.chat_template or "")

    def prompt(self, body):
        """The conversation as the model's own template writes it."""
        messages = []
        for message in body.get("messages") or []:
            content = message.get("content") or ""
            if isinstance(content, list):
                if any(part.get("type") != "text" for part in content):
                    raise Refused("OpenVINO is given text only here")
                content = "\n".join(part.get("text", "") for part in content)
            messages.append({"role": message.get("role", "user"), "content": content})
        if not messages:
            raise Refused("There are no messages to answer")
        more = dict(body.get("chat_template_kwargs") or {})
        if body.get("reasoning_effort"):
            more.setdefault("reasoning_effort", body["reasoning_effort"])
        try:
            return self.tokenizer.apply_chat_template(messages, add_generation_prompt=True, extra_context=more)
        except RuntimeError as error:
            raise Refused(f"The model's template refused: {reason(error)}") from error

    def settings(self, body, room):
        """How to write, out of the request, over what the model comes with:
        which tokens end a reply is in there."""
        def number(key, otherwise):
            value = body.get(key)
            return value if isinstance(value, (int, float)) and not isinstance(value, bool) else otherwise

        how = self.pipeline.get_generation_config()
        how.apply_chat_template = False   # it is, by now
        limit = int(number("max_completion_tokens", number("max_tokens", 0)))
        how.max_new_tokens = min(limit, room) if limit > 0 else room
        how.do_sample = number("temperature", 1.0) > 0
        if how.do_sample:
            how.temperature = float(number("temperature", 1.0))
            how.top_p = float(number("top_p", 1.0)) or 1.0
            how.min_p = float(number("min_p", 0.0))
            top_k = int(number("top_k", 0))
            how.top_k = top_k if top_k > 0 else sys.maxsize
            # Its own is always the same one, and so would be every reply.
            how.rng_seed = int(number("seed", random.getrandbits(31)))
        how.repetition_penalty = float(number("repetition_penalty", 1.0)) or 1.0
        stop = body.get("stop")
        if stop:
            how.stop_strings = {stop} if isinstance(stop, str) else set(stop)
        return how

    def reply(self, body, say):
        """Writes the reply, handing `say` each piece and the voice it is in.
        `say` is False once nobody listens. The end is why it ended and how
        much was read and written."""
        text = self.prompt(body)
        tokens = self.tokenizer.encode(text, add_special_tokens=False)
        read = int(tokens.input_ids.shape[1])
        # A block or so is worked in beside what is read and written.
        room = self.context - read
        if room < 1:
            raise Refused(f"The prompt is {read} tokens long, and the context holds {self.context}")
        voices = Voices() if self.marked else Plain()
        status = self.genai.StreamingStatus

        def on(piece):
            # Called from its own thread, which an exception would end.
            try:
                heard = all(say(voice, words) for voice, words in voices.feed(piece))
            except Exception:  # noqa: BLE001 - whoever listened is gone, in whichever way
                heard = False
            return status.RUNNING if heard else status.CANCEL

        streamer = self.genai.TextStreamer(self.tokenizer, on, {"skip_special_tokens": not self.marked})
        # With pictures it takes the prompt as text and nothing else.
        done = self.pipeline.generate(text if self.sees else tokens, generation_config=self.settings(body, room),
                                      streamer=streamer)
        for voice, words in voices.feed("", last=True):
            say(voice, words)
        wrote = int(done.perf_metrics.get_num_generated_tokens())
        ended = [str(one) for one in getattr(done, "finish_reasons", None) or []]
        return ("length" if ended and "LENGTH" in ended[0] else "stop"), read, wrote


# --- the server -------------------------------------------------------------------

NAME = "default_model"


class Handler(BaseHTTPRequestHandler):
    server_version = "crucible-openvino"

    def log_message(self, *args):
        pass   # one line for each request says nothing Crucible does not

    def _whole(self, status, answer):
        data = json.dumps(answer).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def _event(self, answer):
        self.wfile.write(b"data: " + (answer if isinstance(answer, bytes) else json.dumps(answer).encode()) + b"\n\n")
        self.wfile.flush()

    def do_GET(self):  # noqa: N802 - http.server's name for it
        if self.path.split("?")[0] == "/v1/models":
            self._whole(200, {"object": "list", "data": [{"id": NAME, "object": "model", "owned_by": "openvino"}]})
        else:
            self._whole(404, {"error": {"message": f"there is nothing at {self.path}"}})

    def do_POST(self):  # noqa: N802
        if self.path.split("?")[0] != "/v1/chat/completions":
            return self._whole(404, {"error": {"message": f"there is nothing at {self.path}"}})
        try:
            body = json.loads(self.rfile.read(int(self.headers.get("Content-Length") or 0)))
        except ValueError:
            body = None
        if not isinstance(body, dict):
            return self._whole(400, {"error": {"message": "the request is not JSON"}})
        try:
            with self.server.turn:
                self._chat(body)
        except OSError:
            pass   # whoever asked has gone
        return None

    def _chat(self, body):
        base = {"id": f"chatcmpl-{time.time_ns():x}", "created": int(time.time()), "model": NAME}
        streamed = bool(body.get("stream"))
        said = {"content": "", "reasoning": ""}
        begun = False

        def begin():
            nonlocal begun
            begun = True
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Cache-Control", "no-cache")
            self.end_headers()

        def piece(delta, ended=None):
            self._event({**base, "object": "chat.completion.chunk",
                         "choices": [{"index": 0, "delta": delta, "finish_reason": ended}]})

        def say(voice, words):
            if streamed:
                if not begun:
                    begin()
                    piece({"role": "assistant", "content": ""})
                piece({"reasoning_content" if voice == "reasoning" else "content": words})
            else:
                said[voice] += words
            return True

        try:
            ended, read, wrote = self.server.model.reply(body, say)
        except Refused as error:
            return self._whole(400, {"error": {"message": str(error), "type": "invalid_request_error"}})
        except OSError:
            raise
        except Exception as error:  # noqa: BLE001 - whatever it is, whoever asked is told
            print(f"error: {reason(error)}", file=sys.stderr, flush=True)
            answer = {"error": {"message": reason(error), "type": "server_error"}}
            return self._event(answer) if begun else self._whole(500, answer)

        usage = {"prompt_tokens": read, "completion_tokens": wrote, "total_tokens": read + wrote}
        if not streamed:
            message = {"role": "assistant", "content": said["content"]}
            if said["reasoning"]:
                message["reasoning_content"] = said["reasoning"]
            return self._whole(200, {**base, "object": "chat.completion", "usage": usage,
                                     "choices": [{"index": 0, "message": message, "finish_reason": ended}]})
        if not begun:
            begin()
        piece({}, ended)
        if (body.get("stream_options") or {}).get("include_usage"):
            self._event({**base, "object": "chat.completion.chunk", "choices": [], "usage": usage})
        self._event(b"[DONE]")
        return None


class Server(ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self, port, model):
        super().__init__(("127.0.0.1", port), Handler)
        self.model = model
        self.turn = threading.Lock()


def main(argv=None):
    parser = argparse.ArgumentParser(prog="serve.py")
    parser.add_argument("--model", required=True)
    parser.add_argument("--port", type=int, required=True)
    parser.add_argument("--context", type=int, default=8192)
    parser.add_argument("--card", default="")
    parser.add_argument("--cache", default="")
    given = parser.parse_args(argv)
    try:
        model = Model(given.model, given.context, given.card, given.cache)
        server = Server(given.port, model)
    except Exception as error:  # noqa: BLE001 - Crucible shows the last line of this
        print(f"error: {reason(error)}", file=sys.stderr, flush=True)
        return 1
    print(f"listening on http://127.0.0.1:{given.port}", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    return 0


if __name__ == "__main__":
    sys.exit(main())
