//! Full Frog voice protocol, served by the Strands Rust harness.

use std::{
    future::Future,
    sync::Arc,
    time::{Duration, Instant, SystemTime, UNIX_EPOCH},
};

use aws_config::{BehaviorVersion, retry::RetryConfig, timeout::TimeoutConfig};
use base64::{Engine, engine::general_purpose::STANDARD};
use lambda_runtime::{Error, LambdaEvent, service_fn};
use reqwest::Client;
use serde::Deserialize;
use serde_json::{Value, json};
use strands::{
    agent::{InvokeLimits, InvokeOptions},
    context_manager::ContextManagerStrategy,
    conversation_manager::NullConversationManager,
    models::openai::{OpenAIApi, OpenAIClientConfig, OpenAIModel},
    types::{ContentBlock, Message},
};
use strands_harness::{BuiltinToolsOption, HarnessAgentOptions, create_harness};
use subtle::ConstantTimeEq;
use tokio::sync::OnceCell;

mod context;
use context::{
    MEMORY_PROMPT, MISSING_CONVERSATION_REPLY, Pair, SYSTEM_PROMPT, asks_about_previous_chat,
    decode_conversation, decode_memory, is_forget, parse_answer,
};

const OPENROUTER: &str = "https://openrouter.ai/api/v1";
const CHAT_MODEL: &str = "deepseek/deepseek-v4.1-flash-1017";
const MAX_WAV: usize = 44 + 16000 * 2 * 12;
const MAX_SPEECH: usize = 16000 * 2 * 20;

#[derive(Deserialize)]
struct Credentials {
    #[serde(rename = "DEMO_TOKEN")]
    token: String,
    #[serde(rename = "OPENROUTER_API_KEY")]
    api_key: String,
}

struct App {
    http: Client,
    secrets: aws_sdk_secretsmanager::Client,
    secret_arn: String,
    credentials: OnceCell<Credentials>,
}

impl App {
    async fn credentials(&self) -> Result<&Credentials, Error> {
        self.credentials
            .get_or_try_init(|| async {
                let mut credentials: Credentials = if self.secret_arn.is_empty() {
                    Credentials {
                        token: std::env::var("DEMO_TOKEN")?,
                        api_key: std::env::var("OPENROUTER_API_KEY")?,
                    }
                } else {
                    let secret = self
                        .secrets
                        .get_secret_value()
                        .secret_id(&self.secret_arn)
                        .send()
                        .await?;
                    serde_json::from_str(secret.secret_string().ok_or("Secret unavailable")?)?
                };
                credentials.api_key = credentials.api_key.trim().to_owned();
                if !(32..=64).contains(&credentials.token.len())
                    || !credentials.token.bytes().all(|b| b.is_ascii_hexdigit())
                    || credentials.api_key.is_empty()
                {
                    return Err("Invalid voice configuration".into());
                }
                Ok(credentials)
            })
            .await
    }
}

#[tokio::main]
async fn main() -> Result<(), Error> {
    let config = aws_config::defaults(BehaviorVersion::latest())
        .retry_config(RetryConfig::disabled())
        .timeout_config(
            TimeoutConfig::builder()
                .connect_timeout(Duration::from_secs(2))
                .read_timeout(Duration::from_secs(4))
                .operation_timeout(Duration::from_secs(6))
                .build(),
        )
        .load()
        .await;
    let app = Arc::new(App {
        http: Client::builder()
            .connect_timeout(Duration::from_secs(2))
            .build()?,
        secrets: aws_sdk_secretsmanager::Client::new(&config),
        secret_arn: std::env::var("VOICE_SECRET_ARN").unwrap_or_default(),
        credentials: OnceCell::new(),
    });
    lambda_runtime::run(service_fn(move |event: LambdaEvent<Value>| {
        let app = Arc::clone(&app);
        async move {
            let now = SystemTime::now().duration_since(UNIX_EPOCH)?.as_millis() as u64;
            let budget = Duration::from_millis(
                event
                    .context
                    .deadline
                    .saturating_sub(now.saturating_add(1000))
                    .min(27_000),
            );
            let response =
                tokio::time::timeout(budget, handle(&app, event.payload, Instant::now() + budget))
                    .await
                    .unwrap_or_else(|_| error(504, "Voice timed out. Try again."));
            Ok::<_, Error>(response)
        }
    }))
    .await
}

fn header<'a>(event: &'a Value, name: &str) -> &'a str {
    header_value(event, name)
        .and_then(Value::as_str)
        .unwrap_or("")
}

fn header_value<'a>(event: &'a Value, name: &str) -> Option<&'a Value> {
    event["headers"]
        .as_object()?
        .iter()
        .rev()
        .find(|(key, _)| key.eq_ignore_ascii_case(name))
        .map(|(_, value)| value)
}

fn error(status: u16, message: &str) -> Value {
    json_response(status, json!({"error":message}))
}

fn json_response(status: u16, payload: Value) -> Value {
    json!({"statusCode":status,"headers":{"content-type":"application/json; charset=utf-8","cache-control":"no-store"},
        "body":payload.to_string()})
}

fn clean(text: &str) -> String {
    text.chars()
        .filter(|c| *c == '\n' || !c.is_ascii_control())
        .collect::<String>()
        .trim()
        .chars()
        .take(500)
        .collect()
}

fn valid_wav(wav: &[u8]) -> bool {
    let size = wav.len();
    size >= 44
        && (8000..=MAX_WAV - 44).contains(&(size - 44))
        && size % 2 == 0
        && &wav[..4] == b"RIFF"
        && wav[4..8] == ((size - 8) as u32).to_le_bytes()
        && &wav[8..36] == b"WAVEfmt \x10\0\0\0\x01\0\x01\0\x80\x3e\0\0\0\x7d\0\0\x02\0\x10\0"
        && &wav[36..40] == b"data"
        && wav[40..44] == ((size - 44) as u32).to_le_bytes()
}

fn voice_response(
    reply: &str,
    transcript: &str,
    pcm: &[u8],
    memory: Option<&str>,
    reset_conversation: bool,
) -> Value {
    let mut metadata = json!({"reply":reply,"transcript":transcript});
    if let Some(memory) = memory {
        metadata["memory"] = json!(memory);
    }
    if reset_conversation {
        metadata["reset_conversation"] = json!(true);
    }
    let metadata = metadata.to_string();
    let mut body = (metadata.len() as u32).to_le_bytes().to_vec();
    body.extend_from_slice(metadata.as_bytes());
    body.extend_from_slice(pcm);
    json!({"statusCode":200,"headers":{"content-type":"application/octet-stream","cache-control":"no-store"},
        "isBase64Encoded":true,"body":STANDARD.encode(body)})
}

async fn handle(app: &App, event: Value, deadline: Instant) -> Value {
    if event["rawPath"] != "/voice" || event["requestContext"]["http"]["method"] != "POST" {
        return error(404, "Route not found");
    }
    let Ok(credentials) = app.credentials().await else {
        return error(503, "Voice is unavailable");
    };
    process(&app.http, OPENROUTER, credentials, &event, deadline).await
}

async fn process(
    http: &Client,
    base_url: &str,
    credentials: &Credentials,
    event: &Value,
    deadline: Instant,
) -> Value {
    let expected = format!("Bearer {}", credentials.token);
    if !bool::from(
        header(event, "authorization")
            .as_bytes()
            .ct_eq(expected.as_bytes()),
    ) {
        return error(401, "Device token rejected");
    }
    if !header(event, "content-type")
        .split(';')
        .next()
        .unwrap_or("")
        .trim()
        .eq_ignore_ascii_case("audio/wav")
    {
        return error(415, "Expected audio/wav");
    }
    let Some(body) = event["body"]
        .as_str()
        .filter(|_| event["isBase64Encoded"] == true)
    else {
        return error(400, "Expected WAV bytes");
    };
    if body.len() > 4 * MAX_WAV.div_ceil(3) {
        return error(413, "Invalid body size");
    }
    let Ok(wav) = STANDARD.decode(body) else {
        return error(400, "Invalid WAV payload");
    };
    if wav.len() > MAX_WAV {
        return error(413, "Invalid body size");
    }
    if !valid_wav(&wav) {
        return error(400, "Expected 0.25 to 12 seconds of 16 kHz mono PCM16 WAV");
    }

    let transcribe_only = header(event, "x-strands-mode")
        .trim()
        .eq_ignore_ascii_case("transcribe");
    let memory = if transcribe_only {
        None
    } else if let Some(value) = header_value(event, "x-strands-memory") {
        match decode_memory(value) {
            Ok(memory) => Some(memory),
            Err(_) => return error(400, "Invalid conversation memory"),
        }
    } else {
        None
    };
    let conversation = if transcribe_only {
        vec![]
    } else if let Some(value) = header_value(event, "x-strands-conversation") {
        match decode_conversation(value) {
            Ok(conversation) => conversation,
            Err(_) => return error(400, "Invalid recent conversation"),
        }
    } else {
        vec![]
    };
    if !transcribe_only {
        println!(
            "Voice context pairs={} memory_bytes={}",
            conversation.len(),
            memory.as_ref().map_or(0, String::len)
        );
    }

    let transcript = timed("stt", async {
        let body = audio_request(http, base_url, &credentials.api_key, "/audio/transcriptions",
            json!({"model":"openai/whisper-large-v3-turbo","input_audio":{"data":STANDARD.encode(wav),"format":"wav"},
                "language":"en","provider":{"zdr":true}}), 8, "application/json", 65536).await?;
        let value: Value = serde_json::from_slice(&body)?;
        Ok::<_, Error>(clean(value["text"].as_str().ok_or("No transcript")?))
    }).await;
    let Ok(transcript) = transcript else {
        return error(502, "Transcription unavailable. Try again.");
    };
    if transcript.is_empty() {
        return error(422, "No speech detected. Try again.");
    }
    if transcribe_only {
        return json_response(200, json!({"transcript":transcript}));
    }
    let (reply, memory_update, reset_conversation) = if is_forget(&transcript) {
        (
            "All forgotten. Fresh lily pad, fresh start.".to_owned(),
            Some(String::new()),
            true,
        )
    } else if conversation.is_empty() && asks_about_previous_chat(&transcript) {
        (MISSING_CONVERSATION_REPLY.to_owned(), None, true)
    } else {
        let output = timed(
            "chat",
            answer(
                base_url,
                &credentials.api_key,
                &transcript,
                memory.as_deref(),
                &conversation,
                deadline,
            ),
        )
        .await;
        let Ok(output) = output else {
            return error(502, "Agent unavailable. Try again.");
        };
        let Ok((reply, update)) = parse_answer(&output, memory.is_some()) else {
            return error(502, "Agent unavailable. Try again.");
        };
        (clean(&reply), update, false)
    };
    if reply.is_empty() {
        return error(502, "Agent returned no text");
    }

    let mut pcm = Vec::new();
    if !header(event, "x-strands-tts")
        .trim()
        .eq_ignore_ascii_case("off")
        && deadline.saturating_duration_since(Instant::now()) > Duration::from_secs(7)
    {
        let speech = timed("tts", audio_request(http, base_url, &credentials.api_key, "/audio/speech",
            json!({"model":"elevenlabs/eleven-flash-v2.5","input":reply,"voice":"sarah","response_format":"pcm",
                "provider":{"zdr":true,"options":{"elevenlabs":{"output_format":"pcm_16000"}}}}),
            6, "audio/pcm", MAX_SPEECH)).await;
        if let Ok(speech) = speech {
            if !speech.is_empty() && speech.len() % 2 == 0 {
                pcm = speech;
            }
        }
    }
    voice_response(
        &reply,
        &transcript,
        &pcm,
        memory_update.as_deref(),
        reset_conversation,
    )
}

async fn timed<T>(name: &str, work: impl Future<Output = T>) -> T {
    let start = Instant::now();
    let result = work.await;
    println!(
        "Voice stage={name} elapsed_ms={}",
        start.elapsed().as_millis()
    );
    result
}

async fn audio_request(
    http: &Client,
    base_url: &str,
    key: &str,
    path: &str,
    payload: Value,
    seconds: u64,
    content_type: &str,
    max_bytes: usize,
) -> Result<Vec<u8>, Error> {
    let mut response = http
        .post(format!("{base_url}{path}"))
        .bearer_auth(key)
        .json(&payload)
        .timeout(Duration::from_secs(seconds))
        .send()
        .await?
        .error_for_status()?;
    if response
        .headers()
        .get("content-type")
        .and_then(|h| h.to_str().ok())
        .and_then(|h| h.split(';').next())
        .is_none_or(|kind| !kind.trim().eq_ignore_ascii_case(content_type))
    {
        return Err("Unexpected audio service response".into());
    }
    let mut body = Vec::new();
    while let Some(chunk) = response.chunk().await? {
        if body.len() + chunk.len() > max_bytes {
            return Err("Audio response is too large".into());
        }
        body.extend_from_slice(&chunk);
    }
    Ok(body)
}

async fn answer(
    base_url: &str,
    key: &str,
    message: &str,
    memory: Option<&str>,
    conversation: &[Pair],
    deadline: Instant,
) -> Result<String, Error> {
    let budget = deadline
        .saturating_duration_since(Instant::now())
        .min(Duration::from_secs(10));
    tokio::time::timeout(budget, async {
        let model_id = std::env::var("OPENROUTER_MODEL_ID").ok().filter(|id| !id.is_empty()).unwrap_or_else(|| CHAT_MODEL.to_owned());
        let mut params = json!({"max_tokens":if memory.is_some() {280} else {100},"service_tier":"priority","reasoning":{"enabled":false},
            "provider":{"zdr":true,"sort":"latency"}});
        if memory.is_some() { params["response_format"] = json!({"type":"json_object"}); }
        let model = OpenAIModel::builder()
            .api(OpenAIApi::Chat)
            .model_id(model_id)
            .api_key(key)
            .client_config(
                OpenAIClientConfig::builder()
                    .base_url(base_url)
                    .timeout(Duration::from_secs(10))
                    .max_retries(0_u32)
                    .build(),
            )
            .params(params)
            .build()?;
        let messages: Vec<Message> = conversation.iter().flat_map(|pair| [Message::user(pair.user.clone()), Message::assistant(pair.assistant.clone())]).collect();
        let mut system_prompt = SYSTEM_PROMPT.to_owned();
        if memory.is_some() { system_prompt.push(' '); system_prompt.push_str(MEMORY_PROMPT); }
        system_prompt.push_str(if conversation.is_empty() {
            " There are no recent conversation messages. If a follow-up or pronoun is ambiguous, ask briefly what the user means; do not infer an earlier topic from durable memory."
        } else {
            " Use the recent user and assistant messages to understand follow-ups and pronouns."
        });
        let prompt = memory.map_or_else(|| message.to_owned(), |memory| json!({"conversation_memory":memory,"message":message}).to_string());
        let mut agent = create_harness(
            HarnessAgentOptions::builder()
                .model(model)
                .system_prompt(system_prompt)
                .messages(messages)
                .builtin_tools(BuiltinToolsOption::List(vec![]))
                .builtin_plugins([])
                .session(false)
                .memory(false)
                .skills(false)
                .background_tasks(false)
                .context_manager(ContextManagerStrategy::Disabled)
                .conversation_manager(Arc::new(NullConversationManager::new()))
                .retry_strategy(vec![])
                .printer(false)
                .build(),
        )
        .await?;
        let result = agent
            .invoke_with(
                prompt,
                InvokeOptions::builder()
                    .limits(InvokeLimits::builder().turns(1_u64).build())
                    .build(),
            )
            .await;
        agent.shutdown().await?;
        Ok(result?.last_message().content.iter().filter_map(ContentBlock::as_text).collect::<Vec<_>>().join("\n"))
    })
    .await?
}

#[cfg(test)]
mod tests;
