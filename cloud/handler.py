"""API Gateway v2 handler for the Waveshare voice gadget."""

import base64
import binascii
import json
import logging
import os
import re
import secrets
import struct
import time
from collections.abc import Callable
from dataclasses import dataclass
from functools import cache
from urllib.request import Request, urlopen

from voice_support import (
    DISPLAY_CONTROL_CHARS,
    MAX_CONVERSATION_BYTES,
    MAX_MESSAGE_CHARS,
    MAX_MEMORY_BYTES,
    MAX_REPLY_CHARS,
    MAX_SPEECH_BYTES,
    MAX_VOICE_BODY_BYTES,
    OPENROUTER_MODEL,
    OPENROUTER_URL,
    openrouter_answer,
    parse_answer,
    valid_conversation,
    valid_memory,
    valid_voice_wav,
)

TRANSCRIPTION_MODEL = "openai/whisper-large-v3-turbo"
SPEECH_MODEL = "elevenlabs/eleven-flash-v2.5"
STT_TIMEOUT = 8
CHAT_TIMEOUT = 10
TTS_TIMEOUT = 6
MAX_ENCODED_VOICE_BODY = 4 * ((MAX_VOICE_BODY_BYTES + 2) // 3)
MAX_ENCODED_MEMORY = 4 * ((MAX_MEMORY_BYTES + 2) // 3)
MAX_ENCODED_CONVERSATION = 4 * ((MAX_CONVERSATION_BYTES + 2) // 3)
LOGGER = logging.getLogger(__name__)
LOGGER.setLevel(logging.INFO)


@dataclass(frozen=True)
class VoiceServices:
    transcribe: Callable[[bytes], str]
    answer: Callable[[str, str | None, list[dict[str, str]]], str] | None = None
    synthesize: Callable[[str], bytes] | None = None


def json_response(status: int, payload: dict) -> dict:
    return {
        "statusCode": status,
        "headers": {"content-type": "application/json; charset=utf-8", "cache-control": "no-store"},
        "body": json.dumps(payload, ensure_ascii=False, separators=(",", ":")),
    }


def voice_response(
    reply: str, transcript: str, pcm: bytes, memory: str | None = None, *, reset_conversation: bool = False,
) -> dict:
    metadata = {"reply": reply, "transcript": transcript}
    if memory is not None:
        metadata["memory"] = memory
    if reset_conversation:
        metadata["reset_conversation"] = True
    header = json.dumps(metadata, ensure_ascii=False, separators=(",", ":")).encode()
    body = struct.pack("<I", len(header)) + header + pcm
    return {
        "statusCode": 200,
        "headers": {"content-type": "application/octet-stream", "cache-control": "no-store"},
        "isBase64Encoded": True,
        "body": base64.b64encode(body).decode("ascii"),
    }


def unique_json_object(pairs: list[tuple[str, object]]) -> dict:
    result = dict(pairs)
    if len(result) != len(pairs):
        raise ValueError("Duplicate conversation fields")
    return result


def handle_request(
    event: dict,
    token: str,
    get_services: Callable[[bool], VoiceServices],
    deadline: float,
) -> dict:
    method = event.get("requestContext", {}).get("http", {}).get("method")
    path = event.get("rawPath")
    if method != "POST" or path != "/voice":
        return json_response(404, {"error": "Route not found"})
    if not re.fullmatch(r"[0-9a-fA-F]{32,64}", token):
        return json_response(503, {"error": "Voice is unavailable"})

    headers = {key.lower(): value for key, value in (event.get("headers") or {}).items()}
    authorization = headers.get("authorization", "").encode("utf-8")
    if not secrets.compare_digest(authorization, f"Bearer {token}".encode("ascii")):
        return json_response(401, {"error": "Device token rejected"})
    if headers.get("content-type", "").split(";", 1)[0].strip().lower() != "audio/wav":
        return json_response(415, {"error": "Expected audio/wav"})

    body = event.get("body")
    if not isinstance(body, str) or not event.get("isBase64Encoded"):
        return json_response(400, {"error": "Expected WAV bytes"})
    if len(body) > MAX_ENCODED_VOICE_BODY:
        return json_response(413, {"error": "Invalid body size"})
    try:
        audio = base64.b64decode(body, validate=True)
    except (binascii.Error, ValueError):
        return json_response(400, {"error": "Invalid WAV payload"})
    if len(audio) > MAX_VOICE_BODY_BYTES:
        return json_response(413, {"error": "Invalid body size"})
    if not valid_voice_wav(audio):
        return json_response(400, {"error": "Expected 0.25 to 12 seconds of 16 kHz mono PCM16 WAV"})

    transcribe_only = headers.get("x-strands-mode", "").strip().lower() == "transcribe"
    memory = None
    conversation = []
    if not transcribe_only and "x-strands-memory" in headers:
        try:
            encoded_memory = headers["x-strands-memory"]
            if not isinstance(encoded_memory, str):
                raise ValueError("Memory is invalid")
            encoded_memory = encoded_memory.strip()
            if len(encoded_memory) > MAX_ENCODED_MEMORY:
                raise ValueError("Memory is too large")
            memory = base64.b64decode(encoded_memory, validate=True).decode("utf-8")
            if not valid_memory(memory):
                raise ValueError("Memory is invalid")
        except (binascii.Error, UnicodeError, ValueError):
            return json_response(400, {"error": "Invalid conversation memory"})
    if not transcribe_only and "x-strands-conversation" in headers:
        try:
            encoded_conversation = headers["x-strands-conversation"]
            if not isinstance(encoded_conversation, str):
                raise ValueError("Conversation is invalid")
            encoded_conversation = encoded_conversation.strip()
            if len(encoded_conversation) > MAX_ENCODED_CONVERSATION:
                raise ValueError("Conversation is too large")
            raw_conversation = base64.b64decode(encoded_conversation, validate=True)
            if len(raw_conversation) > MAX_CONVERSATION_BYTES:
                raise ValueError("Conversation is too large")
            conversation = json.loads(raw_conversation.decode("utf-8"), object_pairs_hook=unique_json_object)
            if not valid_conversation(conversation):
                raise ValueError("Conversation is invalid")
        except (binascii.Error, UnicodeError, ValueError, RecursionError):
            return json_response(400, {"error": "Invalid recent conversation"})
    try:
        services = get_services(transcribe_only)
    except Exception as error:
        LOGGER.warning("Voice setup failed (%s)", type(error).__name__)
        return json_response(503, {"error": "Voice is unavailable"})

    started = time.monotonic()
    try:
        transcript = services.transcribe(audio).translate(DISPLAY_CONTROL_CHARS).strip()[:MAX_MESSAGE_CHARS]
    except Exception as error:
        LOGGER.warning("Transcription failed (%s)", type(error).__name__)
        return json_response(502, {"error": "Transcription unavailable. Try again."})
    finally:
        LOGGER.info("Voice stage=stt elapsed_ms=%d", round((time.monotonic() - started) * 1000))
    if not transcript:
        return json_response(422, {"error": "No speech detected. Try again."})
    if transcribe_only:
        return json_response(200, {"transcript": transcript})
    memory_update = None
    forget = re.fullmatch(
        r"(?:please[, ]+)?(?:frog[, ]+)?(?:forget our conversations?|forget everything you remember about me)"
        r"(?:[, ]+please)?[.!?]*",
        transcript.casefold(),
    )
    if forget:
        reply = "All forgotten. Fresh lily pad, fresh start."
        memory_update = ""
    else:
        if services.answer is None:
            return json_response(503, {"error": "Voice is unavailable"})
        started = time.monotonic()
        try:
            output = services.answer(transcript, memory, conversation)
            reply, memory_update = parse_answer(output, memory is not None)
            reply = reply.translate(DISPLAY_CONTROL_CHARS).strip()[:MAX_REPLY_CHARS]
            reply.encode("utf-8")
        except Exception as error:
            LOGGER.warning("Chat failed (%s)", type(error).__name__)
            return json_response(502, {"error": "Agent unavailable. Try again."})
        finally:
            LOGGER.info("Voice stage=chat elapsed_ms=%d", round((time.monotonic() - started) * 1000))
    if not reply:
        return json_response(502, {"error": "Agent returned no text"})

    pcm = b""
    tts_enabled = headers.get("x-strands-tts", "").strip().lower() != "off"
    if tts_enabled and services.synthesize is not None and deadline - time.monotonic() > TTS_TIMEOUT + 1:
        started = time.monotonic()
        try:
            speech = services.synthesize(reply)
            if isinstance(speech, bytes) and 0 < len(speech) <= MAX_SPEECH_BYTES and len(speech) % 2 == 0:
                pcm = speech
        except Exception as error:
            LOGGER.warning("Speech synthesis failed (%s)", type(error).__name__)
        finally:
            LOGGER.info("Voice stage=tts elapsed_ms=%d", round((time.monotonic() - started) * 1000))
    return voice_response(reply, transcript, pcm, memory_update, reset_conversation=bool(forget))


def openrouter_audio(api_key: str, path: str, payload: dict, timeout: int, content_type: str, max_bytes: int) -> bytes:
    request = Request(
        OPENROUTER_URL + path,
        data=json.dumps(payload, separators=(",", ":")).encode(),
        headers={"Authorization": f"Bearer {api_key}", "Content-Type": "application/json"},
        method="POST",
    )
    with urlopen(request, timeout=timeout) as response:
        if response.headers.get_content_type() != content_type:
            raise ValueError("Unexpected audio service response")
        result = response.read(max_bytes + 1)
        if len(result) > max_bytes:
            raise ValueError("Audio service response is too large")
        return result


@cache
def configured_credentials() -> tuple[str, str]:
    secret_arn = os.getenv("VOICE_SECRET_ARN")
    settings = os.environ
    if secret_arn:
        import boto3
        from botocore.config import Config

        client = boto3.client("secretsmanager", config=Config(
            connect_timeout=2, read_timeout=4, retries={"total_max_attempts": 1, "mode": "standard"},
        ))
        settings = json.loads(client.get_secret_value(SecretId=secret_arn)["SecretString"])
    token = settings["DEMO_TOKEN"]
    api_key = settings["OPENROUTER_API_KEY"]
    if not isinstance(token, str) or not isinstance(api_key, str) or not api_key.strip():
        raise ValueError("Voice credentials unavailable")
    return token, api_key.strip()


@cache
def configured_services(transcribe_only: bool) -> VoiceServices:
    _, api_key = configured_credentials()

    def transcribe(audio: bytes) -> str:
        payload = {
            "model": TRANSCRIPTION_MODEL,
            "input_audio": {"data": base64.b64encode(audio).decode("ascii"), "format": "wav"},
            "language": "en",
            "provider": {"zdr": True},
        }
        result = openrouter_audio(api_key, "/audio/transcriptions", payload, STT_TIMEOUT, "application/json", 65536)
        return json.loads(result)["text"]

    if transcribe_only:
        return VoiceServices(transcribe)

    def synthesize(reply: str) -> bytes:
        payload = {
            "model": SPEECH_MODEL,
            "input": reply,
            "voice": "sarah",
            "response_format": "pcm",
            "provider": {"zdr": True, "options": {"elevenlabs": {"output_format": "pcm_16000"}}},
        }
        return openrouter_audio(api_key, "/audio/speech", payload, TTS_TIMEOUT, "audio/pcm", MAX_SPEECH_BYTES)

    logging.getLogger("strands").setLevel(logging.CRITICAL)

    def answer(message: str, memory: str | None, conversation: list[dict[str, str]]) -> str:
        respond = openrouter_answer(api_key, os.getenv("OPENROUTER_MODEL_ID") or OPENROUTER_MODEL, timeout=CHAT_TIMEOUT)
        return respond(message, memory, conversation)

    return VoiceServices(transcribe, answer, synthesize)


def lambda_handler(event: dict, context) -> dict:
    budget = min(context.get_remaining_time_in_millis() / 1000, 27)
    deadline = time.monotonic() + budget
    token = ""
    if event.get("rawPath") == "/voice" and event.get("requestContext", {}).get("http", {}).get("method") == "POST":
        try:
            token, _ = configured_credentials()
        except Exception as error:
            LOGGER.warning("Voice credentials unavailable (%s)", type(error).__name__)
            return json_response(503, {"error": "Voice is unavailable"})
    return handle_request(event, token, configured_services, deadline)
