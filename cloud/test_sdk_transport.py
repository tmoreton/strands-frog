"""Offline wire checks using the pinned Strands/OpenAI SDKs when installed."""

import importlib.metadata
import importlib.util
import json
import unittest
from unittest.mock import patch

from voice_support import OPENROUTER_MODEL, openrouter_answer, parse_answer

SDK_AVAILABLE = all(importlib.util.find_spec(name) is not None for name in ("strands", "openai", "httpx"))


@unittest.skipUnless(SDK_AVAILABLE, "Install cloud requirements to run the offline SDK transport check")
class SDKTransportTest(unittest.TestCase):
    def test_pinned_sdk_sends_priority_and_isolated_ordered_history(self):
        import httpx
        import openai

        self.assertEqual(importlib.metadata.version("strands-agents"), "1.64.0")
        real_client = openai.AsyncOpenAI
        history = [
            {"user": "How do frogs survive winter?", "assistant": "Some freeze safely."},
            {"user": "Which ones?", "assistant": "Wood frogs can."},
        ]
        cases = [
            ("What about their eggs?", "Favorite color: violet.", history),
            ("Hello again.", "Favorite color: violet.", []),
            ("Hello.", None, None),
        ]
        requests = []

        def text(message):
            content = message["content"]
            return content if isinstance(content, str) else "".join(block["text"] for block in content)

        def transport(request):
            data = json.loads(request.content)
            message, memory, conversation = cases[len(requests)]
            requests.append(data)
            self.assertEqual(data["service_tier"], "priority")
            self.assertEqual(data["reasoning"], {"enabled": False})
            self.assertEqual(data["provider"], {"zdr": True, "sort": "latency"})
            self.assertEqual(data["model"], OPENROUTER_MODEL)
            self.assertEqual(data["max_tokens"], 280 if memory is not None else 100)
            turns = data["messages"]
            expected = [(role, pair[role]) for pair in conversation or [] for role in ("user", "assistant")]
            self.assertEqual([(turn["role"], text(turn)) for turn in turns[1:-1]], expected)
            self.assertEqual(turns[0]["role"], "system")
            self.assertEqual(turns[-1]["role"], "user")
            if memory is not None:
                self.assertEqual(json.loads(text(turns[-1])), {"conversation_memory": memory, "message": message})
                self.assertEqual(data["response_format"], {"type": "json_object"})
            else:
                self.assertEqual(text(turns[-1]), message)
                self.assertNotIn("response_format", data)
            if not conversation:
                self.assertIn("no recent conversation messages", text(turns[0]))

            content = json.dumps({"reply": "Hello.", "memory": "Favorite color: violet."}) if memory is not None else "Hello."
            common = {"id": "chatcmpl-local", "object": "chat.completion.chunk", "created": 0, "model": OPENROUTER_MODEL}
            events = [
                {**common, "choices": [{"index": 0, "delta": {"role": "assistant", "content": content}, "finish_reason": None}]},
                {**common, "choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]},
                {**common, "choices": [], "usage": {"prompt_tokens": 10, "completion_tokens": 10, "total_tokens": 20}},
            ]
            body = "".join("data: " + json.dumps(event) + "\n\n" for event in events) + "data: [DONE]\n\n"
            return httpx.Response(200, headers={"content-type": "text/event-stream"}, content=body)

        def client(**kwargs):
            return real_client(**kwargs, http_client=httpx.AsyncClient(transport=httpx.MockTransport(transport)))

        with patch("strands.models.openai.openai.AsyncOpenAI", side_effect=client):
            answer = openrouter_answer("local-test-key", OPENROUTER_MODEL, timeout=10)
            for message, memory, conversation in cases:
                reply, _ = parse_answer(answer(message, memory, conversation), memory is not None)
                self.assertEqual(reply, "Hello.")
        self.assertEqual(len(requests), len(cases))
        self.assertEqual(len(history), 2)


if __name__ == "__main__":
    unittest.main()
