# SPDX-License-Identifier: MIT
"""serve.py with a stand-in for OpenVINO, which is a large install and needs
a model: what is asked of it, and what is made of what it says. The words are
the test's own, so every reply is known.
"""

import contextlib
import http.client
import io
import json
import os
import sys
import threading
import time
import types
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))

import serve  # noqa: E402


class Config:
    """A generation config: whatever is set on it."""

    def __init__(self):
        self.eos_token_id = 7


class Tokenizer:
    def __init__(self, chat_template):
        self.chat_template = chat_template
        self.asked = None

    def apply_chat_template(self, messages, add_generation_prompt, extra_context):
        self.asked = (messages, extra_context)
        if extra_context.get("reasoning_effort") == "odd":
            raise RuntimeError("Exception from src/x.cpp:12:\nCheck 'ok' failed at y.cpp:3:\nUnexpected effort odd")
        return "".join(f"[{one['role']}]{one['content']}" for one in messages) + "[assistant]"

    def encode(self, text, add_special_tokens):
        assert add_special_tokens is False   # the template has written them
        return types.SimpleNamespace(input_ids=types.SimpleNamespace(shape=(1, len(text.split()))), text=text)


class Status:
    RUNNING = "running"
    CANCEL = "cancel"


class Streamer:
    def __init__(self, tokenizer, on, options):
        self.on, self.options = on, options


class Pipeline:
    """Says `pieces`, one token each, up to its limit."""

    def __init__(self, pieces, chat_template="plain"):
        self.pieces, self.tokenizer = pieces, Tokenizer(chat_template)
        self.config = self.streamer = self.prompt = None
        self.wrote = 0
        self.slow = 0

    def get_tokenizer(self):
        return self.tokenizer

    def get_generation_config(self):
        return Config()

    def generate(self, prompt, generation_config, streamer):
        self.prompt, self.config, self.streamer, self.wrote = prompt, generation_config, streamer, 0
        why = "GenerationFinishReason.STOP"
        for piece in self.pieces:
            if isinstance(piece, Exception):
                raise piece
            if self.wrote >= generation_config.max_new_tokens:
                why = "GenerationFinishReason.LENGTH"
                break
            self.wrote += 1
            time.sleep(self.slow)
            if streamer.on(piece) == Status.CANCEL:
                break
        return types.SimpleNamespace(finish_reasons=[why], perf_metrics=types.SimpleNamespace(
            get_num_generated_tokens=lambda: self.wrote))


def model_of(pipeline, context=64):
    """A Model around `pipeline`, without the loading of one."""
    model = serve.Model.__new__(serve.Model)
    model.genai = types.SimpleNamespace(StreamingStatus=Status, TextStreamer=Streamer)
    model.context, model.pipeline, model.tokenizer = context, pipeline, pipeline.tokenizer
    model.sees = False
    model.marked = serve.marked(pipeline.tokenizer.chat_template)
    return model


HARMONY = "{{ '<|channel|>' }}"
GEMMA = "{{ '<|channel>thought' }}"


def told(voices, pieces):
    """What comes of `pieces`: the reasoning, and the answer."""
    said = {"reasoning": "", "content": ""}
    for piece in pieces:
        for voice, words in voices.feed(piece):
            said[voice] += words
    for voice, words in voices.feed("", last=True):
        said[voice] += words
    return said["reasoning"], said["content"]


class VoicesTest(unittest.TestCase):
    def every_way(self, text):
        """The same however the text is cut: whole, by the letter, and by threes."""
        ways = {told(serve.Voices(), cut) for cut in
                ([text], list(text), [text[i:i + 3] for i in range(0, len(text), 3)])}
        self.assertEqual(len(ways), 1, ways)
        return ways.pop()

    def test_gpt_oss(self):
        self.assertEqual(
            self.every_way("<|channel|>analysis<|message|>They ask 2 < 3.<|end|>"
                           "<|start|>assistant<|channel|>final<|message|>Yes, 2 < 3.<|return|>"),
            ("They ask 2 < 3.", "Yes, 2 < 3."))

    def test_gemma(self):
        self.assertEqual(self.every_way("<|channel>thought\nA greeting.\n<channel|>Hello! <3"),
                         ("A greeting.\n", "Hello! <3"))
        # It may think of nothing, and may not think at all.
        self.assertEqual(self.every_way("<|channel>thought\n<channel|>Hello!"), ("", "Hello!"))
        self.assertEqual(self.every_way("Hello!"), ("", "Hello!"))

    def test_a_smaller_than_sign_does_not_hold_the_rest_back(self):
        voices = serve.Voices()
        self.assertEqual(voices.feed("if a <"), [("content", "if a ")])
        self.assertEqual(voices.feed(" b and so on and on"), [])
        self.assertEqual(voices.feed(" and on"), [("content", "< b and so on and on and on")])

    def test_code_is_left_as_it_is(self):
        text = "std::vector<int> a; <b>x</b> <think>no</think>"
        self.assertEqual(self.every_way(text), ("", text))
        self.assertEqual(told(serve.Plain(), [text]), ("", text))


class CardTest(unittest.TestCase):
    TWO = [("CPU", "Intel(R) Core(TM) i7"), ("GPU.0", "Intel(R) UHD Graphics 770 (iGPU)"),
           ("GPU.1", "Intel(R) Arc(TM) B580 Graphics (dGPU)"), ("GPU.2", "NVIDIA GeForce RTX 4070")]

    def test_the_card_that_was_asked_for(self):
        self.assertEqual(serve.device_for("", self.TWO), "CPU")
        self.assertEqual(serve.device_for("Intel(R) Arc(TM) B580 Graphics", self.TWO), "GPU.1")
        self.assertEqual(serve.device_for("Intel UHD Graphics 770", self.TWO), "GPU.0")
        # Called something else here, it is still the one of Intel's there is.
        self.assertEqual(serve.device_for("DG2 [Arc]", self.TWO[:2]), "GPU.0")

    def test_no_card_of_intels(self):
        with self.assertRaisesRegex(RuntimeError, "does not see Arc B580"):
            serve.device_for("Arc B580", [self.TWO[0], self.TWO[3]])


class ReasonTest(unittest.TestCase):
    def test_the_line_that_says_it(self):
        self.assertEqual(serve.reason(RuntimeError(
            "Exception from src/inference/src/cpp/core.cpp:97:\nCheck 'x' failed at src/a.cpp:3:\n[GPU]\nOut of memory\nmore")),
            "Out of memory")
        self.assertEqual(serve.reason(ValueError("plain")), "plain")
        self.assertEqual(serve.reason(ValueError()), "ValueError")


class ServerTest(unittest.TestCase):
    def serve(self, pipeline, context=64):
        self.pipeline = pipeline
        self.server = serve.Server(0, model_of(pipeline, context))
        self.port = self.server.server_address[1]
        thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        thread.start()
        self.addCleanup(thread.join, 5)
        self.addCleanup(self.server.server_close)
        self.addCleanup(self.server.shutdown)

    def ask(self, body, path="/v1/chat/completions"):
        asked = http.client.HTTPConnection("127.0.0.1", self.port, timeout=10)
        self.addCleanup(asked.close)
        asked.request("POST" if body is not None else "GET", path,
                      body if isinstance(body, (bytes, type(None))) else json.dumps(body))
        answer = asked.getresponse()
        return answer.status, answer.read().decode()

    def events(self, body):
        status, text = self.ask({"stream": True, "messages": [{"role": "user", "content": "Hi"}], **body})
        self.assertEqual(status, 200)
        lines = [line[6:] for line in text.split("\n\n") if line]
        self.assertEqual(lines[-1], "[DONE]")
        return [json.loads(line) for line in lines[:-1]]

    def test_a_whole_reply(self):
        self.serve(Pipeline(["Hello", " there"]))
        status, text = self.ask({"messages": [{"role": "system", "content": "Be kind."}, {"role": "user", "content": "Hi"}],
                                 "max_tokens": 9, "temperature": 0})
        self.assertEqual(status, 200)
        answer = json.loads(text)
        self.assertEqual(answer["choices"][0]["message"], {"role": "assistant", "content": "Hello there"})
        self.assertEqual(answer["choices"][0]["finish_reason"], "stop")
        self.assertEqual(answer["usage"], {"prompt_tokens": 2, "completion_tokens": 2, "total_tokens": 4})
        self.assertEqual(self.pipeline.prompt.text, "[system]Be kind.[user]Hi[assistant]")
        how = self.pipeline.config
        self.assertEqual((how.max_new_tokens, how.do_sample, how.apply_chat_template, how.eos_token_id), (9, False, False, 7))

    def test_a_streamed_reply(self):
        self.serve(Pipeline(["One", " two", " three"]))
        got = self.events({"stream_options": {"include_usage": True}, "max_tokens": 2})
        self.assertEqual("".join(one["choices"][0]["delta"].get("content", "") for one in got[:-1]), "One two")
        self.assertEqual(got[-2]["choices"][0]["finish_reason"], "length")
        self.assertEqual(got[-1]["choices"], [])
        self.assertEqual(got[-1]["usage"]["completion_tokens"], 2)
        # Nobody asked how much it was.
        self.assertTrue(all("usage" not in one for one in self.events({})))

    def test_thinking_is_told_from_the_answer(self):
        self.serve(Pipeline(["<|channel>", "thought", "\nHm.", "<channel|>", "Hello"], GEMMA))
        got = [one["choices"][0]["delta"] for one in self.events({})]
        self.assertEqual("".join(one.get("reasoning_content", "") for one in got), "Hm.")
        self.assertEqual("".join(one.get("content", "") for one in got), "Hello")
        self.assertEqual(self.pipeline.streamer.options, {"skip_special_tokens": False})
        whole = json.loads(self.ask({"messages": [{"role": "user", "content": "Hi"}]})[1])["choices"][0]["message"]
        self.assertEqual((whole["reasoning_content"], whole["content"]), ("Hm.", "Hello"))

    def test_the_switches_reach_the_template(self):
        self.serve(Pipeline(["Hi"], HARMONY))
        self.events({"chat_template_kwargs": {"enable_thinking": False}, "reasoning_effort": "low"})
        self.assertEqual(self.pipeline.tokenizer.asked[1], {"enable_thinking": False, "reasoning_effort": "low"})
        status, text = self.ask({"messages": [{"role": "user", "content": "Hi"}], "reasoning_effort": "odd"})
        self.assertEqual(status, 400)
        self.assertEqual(json.loads(text)["error"]["message"], "The model's template refused: Unexpected effort odd")

    def test_the_sampling(self):
        self.serve(Pipeline(["Hi"]))
        seeds = set()
        for _ in range(4):
            self.events({"temperature": 0.5, "top_p": 0.9, "min_p": 0.05, "top_k": 40, "repetition_penalty": 1.1, "stop": "\n"})
            seeds.add(self.pipeline.config.rng_seed)
        how = self.pipeline.config
        self.assertEqual((how.do_sample, how.temperature, how.top_p, how.min_p, how.top_k, how.repetition_penalty, how.stop_strings),
                         (True, 0.5, 0.9, 0.05, 40, 1.1, {"\n"}))
        self.assertGreater(len(seeds), 1)   # its own is always the same
        self.events({"seed": 5, "top_k": 0})
        self.assertEqual((self.pipeline.config.rng_seed, self.pipeline.config.top_k), (5, sys.maxsize))

    def test_no_more_than_the_context_holds(self):
        self.serve(Pipeline(["a"] * 50), context=12)
        got = self.events({"messages": [{"role": "user", "content": "one two three"}], "max_tokens": 40,
                           "stream_options": {"include_usage": True}})
        self.assertEqual(got[-1]["usage"], {"prompt_tokens": 3, "completion_tokens": 9, "total_tokens": 12})
        status, text = self.ask({"messages": [{"role": "user", "content": "word " * 12}]})
        self.assertEqual(status, 400)
        self.assertIn("13 tokens long, and the context holds 12", json.loads(text)["error"]["message"])

    def test_what_it_will_not_take(self):
        self.serve(Pipeline(["Hi"]))
        self.assertEqual(self.ask(b"{not json")[0], 400)
        self.assertEqual(self.ask(b"[1]")[0], 400)
        self.assertEqual(self.ask({"messages": []})[0], 400)
        self.assertEqual(self.ask({"messages": [{"role": "user", "content": [{"type": "image_url"}]}]})[0], 400)
        self.assertEqual(self.ask({"messages": []}, "/v1/completions")[0], 404)
        self.assertEqual(self.ask(None, "/nothing")[0], 404)
        self.assertEqual(json.loads(self.ask(None, "/v1/models")[1])["data"][0]["id"], serve.NAME)
        # Text in parts is text.
        self.assertEqual(self.ask({"messages": [{"role": "user", "content": [{"type": "text", "text": "Hi"}]}]})[0], 200)

    def test_what_goes_wrong_is_said(self):
        self.serve(Pipeline([RuntimeError("Exception from a.cpp:1:\nNo memory left")]))
        with contextlib.redirect_stderr(io.StringIO()) as printed:
            status, text = self.ask({"messages": [{"role": "user", "content": "Hi"}]})
        self.assertEqual((status, json.loads(text)["error"]["message"]), (500, "No memory left"))
        self.assertIn("error: No memory left", printed.getvalue())
        # In the middle of a reply it is an event, since the reply has begun.
        self.pipeline.pieces = ["One", RuntimeError("No memory left")]
        with contextlib.redirect_stderr(io.StringIO()):
            status, text = self.ask({"stream": True, "messages": [{"role": "user", "content": "Hi"}]})
        self.assertEqual(status, 200)
        self.assertEqual(json.loads(text.strip().split("\n\n")[-1][6:])["error"]["message"], "No memory left")

    def test_a_reply_nobody_reads_stops(self):
        self.serve(Pipeline(["word "] * 2000), context=4000)
        self.pipeline.slow = 0.005
        asked = http.client.HTTPConnection("127.0.0.1", self.port, timeout=10)
        asked.request("POST", "/v1/chat/completions",
                      json.dumps({"stream": True, "messages": [{"role": "user", "content": "Hi"}]}))
        answer = asked.getresponse()
        answer.read(60)
        answer.close()
        asked.close()
        # The next one is not kept waiting for the rest of it.
        began = time.monotonic()
        self.assertEqual(self.ask({"messages": [{"role": "user", "content": "Hi"}], "max_tokens": 1})[0], 200)
        self.assertLess(time.monotonic() - began, 5)


class LoadTest(unittest.TestCase):
    """What OpenVINO is given as a model loads, and what is said of one that
    does not."""

    def setUp(self):
        self.given = {}
        test = self

        class Core:
            available_devices = ["CPU", "GPU"]

            def get_property(self, name, key):
                return {"CPU": "Intel(R) Core(TM) i7", "GPU": "Intel(R) Arc(TM) B580 Graphics"}[name]

        def pipeline(kind):
            def make(folder, device, **options):
                test.given = {"kind": kind, "folder": folder, "device": device, **options}
                if "broken" in folder:
                    raise RuntimeError("Exception from src/a.cpp:1:\nCheck 'x' failed at b.cpp:2:\nCould not find a model")
                return Pipeline(["Hi"])
            return make

        genai = types.ModuleType("openvino_genai")
        genai.SchedulerConfig = lambda: types.SimpleNamespace()
        genai.LLMPipeline, genai.VLMPipeline = pipeline("text"), pipeline("sees")
        openvino = types.ModuleType("openvino")
        openvino.Core = Core
        before = {name: sys.modules.get(name) for name in ("openvino", "openvino_genai", "openvino_telemetry")}
        sys.modules.update(openvino=openvino, openvino_genai=genai)

        def back():
            for name, module in before.items():
                if module is None:
                    sys.modules.pop(name, None)
                else:
                    sys.modules[name] = module
        self.addCleanup(back)

    def test_on_the_processor_and_on_a_card(self):
        serve.Model("some/folder", 8192)
        self.assertEqual((self.given["kind"], self.given["device"]), ("text", "CPU"))
        self.assertEqual(self.given["scheduler_config"].num_kv_blocks, 8192 // 32 + 32)
        self.assertTrue(self.given["scheduler_config"].enable_prefix_caching)
        self.assertNotIn("CACHE_DIR", self.given)
        serve.Model("some/folder", 8192, "Intel Arc B580", "kept")
        self.assertEqual((self.given["device"], self.given["CACHE_DIR"]), ("GPU", "kept"))
        self.assertEqual(self.given["scheduler_config"].num_kv_blocks, 8192 // 16 + 32)

    def test_nobody_is_told(self):
        serve.Model("some/folder", 8192)
        with self.assertRaises(ImportError):
            import openvino_telemetry  # noqa: F401 - what it tells Google Analytics with

    def test_one_that_does_not_load(self):
        with contextlib.redirect_stderr(io.StringIO()) as printed:
            self.assertEqual(serve.main(["--model", "broken", "--port", "0"]), 1)
        self.assertEqual(printed.getvalue().strip().splitlines()[-1], "error: Could not find a model")


if __name__ == "__main__":
    unittest.main()
