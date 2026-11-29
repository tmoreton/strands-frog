//! Stateless microphone → Whisper → Strands Rust harness → speech.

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
};
use strands_harness::{BuiltinToolsOption, HarnessAgentOptions, create_harness};
use subtle::ConstantTimeEq;
use tokio::sync::OnceCell;

const OPENROUTER: &str = "https://openrouter.ai/api/v1";
const CHAT_MODEL: &str = "deepseek/deepseek-v4.1-flash-1017";
const MAX_WAV: usize = 44 + 16000 * 2 * 12;
const MAX_SPEECH: usize = 16000 * 2 * 20;
const FROG_PROMPT: &str = "You are Frog, a playful, kind tiny frog companion on a pocket display. \
    Give useful, direct answers in one short sentence, usually under 25 words. \
    Add a second sentence only when needed. Use plain English without markdown or emoji. \
    A little frog humor or an occasional ribbit is welcome when it fits.";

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
                let secret = self
                    .secrets
                    .get_secret_value()
                    .secret_id(&self.secret_arn)
                    .send()
                    .await?;
                let mut credentials: Credentials =
                    serde_json::from_str(secret.secret_string().ok_or("Secret unavailable")?)?;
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
    event["headers"]
        .as_object()
        .and_then(|headers| {
            headers
                .iter()
                .find(|(key, _)| key.eq_ignore_ascii_case(name))
                .and_then(|(_, value)| value.as_str())
        })
        .unwrap_or("")
}

fn error(status: u16, message: &str) -> Value {
    json!({"statusCode":status,"headers":{"content-type":"application/json; charset=utf-8","cache-control":"no-store"},
        "body":json!({"error":message}).to_string()})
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

fn voice_response(reply: &str, transcript: &str, pcm: &[u8]) -> Value {
    let metadata = json!({"reply":reply,"transcript":transcript}).to_string();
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
    let reply = timed(
        "chat",
        answer(base_url, &credentials.api_key, &transcript, deadline),
    )
    .await;
    let Ok(reply) = reply else {
        return error(502, "Agent unavailable. Try again.");
    };
    let reply = clean(&reply);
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
    voice_response(&reply, &transcript, &pcm)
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
        .map(str::trim)
        != Some(content_type)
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
    deadline: Instant,
) -> Result<String, Error> {
    let budget = deadline
        .saturating_duration_since(Instant::now())
        .min(Duration::from_secs(10));
    tokio::time::timeout(budget, async {
        let model = OpenAIModel::builder()
            .api(OpenAIApi::Chat)
            .model_id(CHAT_MODEL)
            .api_key(key)
            .client_config(
                OpenAIClientConfig::builder()
                    .base_url(base_url)
                    .timeout(Duration::from_secs(10))
                    .max_retries(0_u32)
                    .build(),
            )
            .params(
                json!({"max_tokens":100,"service_tier":"priority","reasoning":{"enabled":false},
            "provider":{"zdr":true,"sort":"latency"}}),
            )
            .build()?;
        let mut agent = create_harness(
            HarnessAgentOptions::builder()
                .model(model)
                .system_prompt(FROG_PROMPT)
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
                message,
                InvokeOptions::builder()
                    .limits(InvokeLimits::builder().turns(1_u64).build())
                    .build(),
            )
            .await;
        agent.shutdown().await?;
        Ok(result?.to_string())
    })
    .await?
}

#[cfg(test)]
mod tests;
