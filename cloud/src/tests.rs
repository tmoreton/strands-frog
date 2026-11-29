use super::*;
use tokio::{
    io::{AsyncReadExt, AsyncWriteExt},
    net::TcpListener,
};

fn credentials() -> Credentials {
    Credentials {
        token: "0".repeat(48),
        api_key: "local-test-key".into(),
    }
}

fn wav(bytes: usize) -> Vec<u8> {
    let mut audio = Vec::from(&b"RIFF"[..]);
    audio.extend_from_slice(&((bytes + 36) as u32).to_le_bytes());
    audio
        .extend_from_slice(b"WAVEfmt \x10\0\0\0\x01\0\x01\0\x80\x3e\0\0\0\x7d\0\0\x02\0\x10\0data");
    audio.extend_from_slice(&(bytes as u32).to_le_bytes());
    audio.resize(44 + bytes, 0);
    audio
}

fn event(tts: &str) -> Value {
    json!({"version":"2.0","rawPath":"/voice","requestContext":{"http":{"method":"POST"}},
        "headers":{"Authorization":format!("Bearer {}",credentials().token),"Content-Type":"audio/wav","X-Strands-TTS":tts},
        "isBase64Encoded":true,"body":STANDARD.encode(wav(8000))})
}

fn unpack(response: &Value) -> (Value, Vec<u8>) {
    assert_eq!(response["statusCode"], 200);
    assert_eq!(response["isBase64Encoded"], true);
    let body = STANDARD.decode(response["body"].as_str().unwrap()).unwrap();
    let size = u32::from_le_bytes(body[..4].try_into().unwrap()) as usize;
    (
        serde_json::from_slice(&body[4..4 + size]).unwrap(),
        body[4 + size..].to_vec(),
    )
}

#[test]
fn wav_limits_and_format_are_enforced() {
    assert!(valid_wav(&wav(8000)));
    assert!(valid_wav(&wav(MAX_WAV - 44)));
    for size in [0, 7998, 8001, MAX_WAV - 42] {
        assert!(!valid_wav(&wav(size)));
    }
    for offset in [0, 4, 8, 16, 20, 22, 24, 28, 32, 34, 36, 40] {
        let mut invalid = wav(8000);
        invalid[offset] ^= 1;
        assert!(!valid_wav(&invalid));
    }
    assert!(!valid_wav(b"short"));
}

#[test]
fn binary_envelope_and_display_cleanup_are_compatible() {
    let (metadata, pcm) = unpack(&voice_response("Très bien.", "Hello.", &[1, 0, 2, 0]));
    assert_eq!(
        metadata,
        json!({"reply":"Très bien.","transcript":"Hello."})
    );
    assert_eq!(pcm, [1, 0, 2, 0]);
    assert_eq!(clean(" \tHello\0\x7f\nthere. "), "Hello\nthere.");
    assert_eq!(clean(&"é".repeat(501)).chars().count(), 500);
}

#[tokio::test]
async fn invalid_requests_do_not_reach_a_provider() {
    let http = Client::new();
    let credentials = credentials();
    let mut request = event("off");
    request["headers"]["Authorization"] = json!("Bearer wrong");
    assert_eq!(
        process(
            &http,
            "http://127.0.0.1:1",
            &credentials,
            &request,
            Instant::now()
        )
        .await["statusCode"],
        401
    );
    request = event("off");
    request["headers"]["Content-Type"] = json!("application/json");
    assert_eq!(
        process(
            &http,
            "http://127.0.0.1:1",
            &credentials,
            &request,
            Instant::now()
        )
        .await["statusCode"],
        415
    );
    request = event("off");
    request["body"] = json!("!!");
    assert_eq!(
        process(
            &http,
            "http://127.0.0.1:1",
            &credentials,
            &request,
            Instant::now()
        )
        .await["statusCode"],
        400
    );
    request = event("off");
    request["body"] = json!(STANDARD.encode(wav(MAX_WAV)));
    assert_eq!(
        process(
            &http,
            "http://127.0.0.1:1",
            &credentials,
            &request,
            Instant::now()
        )
        .await["statusCode"],
        413
    );
}

fn chat(text: &str) -> Vec<u8> {
    let common = json!({"id":"chatcmpl-local","object":"chat.completion.chunk","created":0,"model":CHAT_MODEL});
    let mut first = common.clone();
    first["choices"] =
        json!([{"index":0,"delta":{"role":"assistant","content":text},"finish_reason":null}]);
    let mut last = common;
    last["choices"] = json!([{"index":0,"delta":{},"finish_reason":"stop"}]);
    format!("data: {first}\n\ndata: {last}\n\ndata: [DONE]\n\n").into_bytes()
}

type Reply = (&'static str, u16, &'static str, Vec<u8>);

async fn server(replies: Vec<Reply>) -> (String, tokio::task::JoinHandle<Vec<Value>>) {
    let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let url = format!("http://{}", listener.local_addr().unwrap());
    let task = tokio::spawn(async move {
        let mut requests = Vec::new();
        for (path, status, kind, body) in replies {
            let (mut socket, _) = listener.accept().await.unwrap();
            let mut bytes = Vec::new();
            let (header_end, length) = loop {
                let mut chunk = [0u8; 8192];
                let n = socket.read(&mut chunk).await.unwrap();
                assert!(n > 0);
                bytes.extend_from_slice(&chunk[..n]);
                if let Some(end) = bytes.windows(4).position(|w| w == b"\r\n\r\n") {
                    let headers = String::from_utf8_lossy(&bytes[..end]);
                    assert!(headers.starts_with(&format!("POST {path} HTTP/1.1")));
                    let length = headers
                        .lines()
                        .find_map(|line| {
                            line.to_ascii_lowercase()
                                .strip_prefix("content-length:")
                                .map(|n| n.trim().parse::<usize>().unwrap())
                        })
                        .unwrap();
                    break (end + 4, length);
                }
            };
            while bytes.len() < header_end + length {
                let mut chunk = [0u8; 8192];
                let n = socket.read(&mut chunk).await.unwrap();
                assert!(n > 0);
                bytes.extend_from_slice(&chunk[..n]);
            }
            requests.push(serde_json::from_slice(&bytes[header_end..header_end + length]).unwrap());
            let response = format!(
                "HTTP/1.1 {status} OK\r\nContent-Type: {kind}\r\nContent-Length: {}\r\nConnection: close\r\n\r\n",
                body.len()
            );
            socket.write_all(response.as_bytes()).await.unwrap();
            socket.write_all(&body).await.unwrap();
        }
        requests
    });
    (url, task)
}

fn stt(text: &str) -> Reply {
    (
        "/audio/transcriptions",
        200,
        "application/json",
        json!({"text":text}).to_string().into_bytes(),
    )
}
fn completion(text: &str) -> Reply {
    ("/chat/completions", 200, "text/event-stream", chat(text))
}

async fn requests(task: tokio::task::JoinHandle<Vec<Value>>) -> Vec<Value> {
    tokio::time::timeout(Duration::from_secs(5), task)
        .await
        .unwrap()
        .unwrap()
}

#[tokio::test]
async fn real_strands_harness_is_one_call_and_stateless() {
    let (url, task) = server(vec![
        stt("Hello."),
        completion("Ribbit, hello."),
        stt("Another question."),
        completion("Another answer."),
    ])
    .await;
    let http = Client::new();
    let credentials = credentials();
    let first = process(
        &http,
        &url,
        &credentials,
        &event("off"),
        Instant::now() + Duration::from_secs(27),
    )
    .await;
    let second = process(
        &http,
        &url,
        &credentials,
        &event("off"),
        Instant::now() + Duration::from_secs(27),
    )
    .await;
    assert_eq!(
        unpack(&first),
        (
            json!({"reply":"Ribbit, hello.","transcript":"Hello."}),
            vec![]
        )
    );
    assert_eq!(
        unpack(&second),
        (
            json!({"reply":"Another answer.","transcript":"Another question."}),
            vec![]
        )
    );
    let calls = requests(task).await;
    assert_eq!(calls.len(), 4);
    for request in [&calls[1], &calls[3]] {
        assert_eq!(request["model"], CHAT_MODEL);
        assert_eq!(request["service_tier"], "priority");
        assert_eq!(request["reasoning"], json!({"enabled":false}));
        assert_eq!(request["provider"], json!({"zdr":true,"sort":"latency"}));
        assert_eq!(request["max_tokens"], 100);
        assert_eq!(request["messages"].as_array().unwrap().len(), 2);
        assert!(request["tools"].as_array().is_none_or(Vec::is_empty));
    }
    assert!(!calls[3]["messages"].to_string().contains("Ribbit, hello"));
}

#[tokio::test]
async fn speech_and_speech_failure_preserve_the_wire_contract() {
    for (status, kind, body, expected) in [
        (200, "audio/pcm", vec![1, 0, 2, 0], vec![1, 0, 2, 0]),
        (503, "application/json", b"{}".to_vec(), vec![]),
    ] {
        let (url, task) = server(vec![
            stt("Hello."),
            completion("Hello there."),
            ("/audio/speech", status, kind, body),
        ])
        .await;
        let response = process(
            &Client::new(),
            &url,
            &credentials(),
            &event("on"),
            Instant::now() + Duration::from_secs(27),
        )
        .await;
        assert_eq!(
            unpack(&response),
            (
                json!({"reply":"Hello there.","transcript":"Hello."}),
                expected
            )
        );
        let calls = requests(task).await;
        assert_eq!(calls.len(), 3);
        assert_eq!(calls[2]["voice"], "sarah");
        assert_eq!(calls[2]["response_format"], "pcm");
    }
}

#[tokio::test]
async fn silence_and_deadline_skip_unneeded_provider_calls() {
    let (url, task) = server(vec![stt(" \n ")]).await;
    assert_eq!(
        process(
            &Client::new(),
            &url,
            &credentials(),
            &event("on"),
            Instant::now()
        )
        .await["statusCode"],
        422
    );
    assert_eq!(requests(task).await.len(), 1);
    let (url, task) = server(vec![stt("Hello."), completion("Hello there.")]).await;
    let response = process(
        &Client::new(),
        &url,
        &credentials(),
        &event("on"),
        Instant::now() + Duration::from_secs(7),
    )
    .await;
    assert!(unpack(&response).1.is_empty());
    assert_eq!(requests(task).await.len(), 2);
}

#[tokio::test]
async fn chat_timeout_covers_a_stalled_stream_after_headers() {
    let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let url = format!("http://{}", listener.local_addr().unwrap());
    let task = tokio::spawn(async move {
        let (mut socket, _) = listener.accept().await.unwrap();
        let mut request = [0u8; 8192];
        assert!(socket.read(&mut request).await.unwrap() > 0);
        socket.write_all(b"HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nContent-Length: 100000\r\n\r\ndata:").await.unwrap();
        std::future::pending::<()>().await;
    });
    let result = tokio::time::timeout(
        Duration::from_secs(2),
        answer(
            &url,
            "local-test-key",
            "Hello.",
            Instant::now() + Duration::from_millis(150),
        ),
    )
    .await;
    task.abort();
    assert!(
        result
            .expect("Whole-chat deadline must bound the stream")
            .is_err()
    );
}

#[tokio::test]
async fn audio_responses_have_size_and_type_limits() {
    for (kind, body) in [("audio/pcm", vec![0; 10]), ("text/plain", vec![0; 2])] {
        let (url, task) = server(vec![("/audio/speech", 200, kind, body)]).await;
        assert!(
            audio_request(
                &Client::new(),
                &url,
                "local-test-key",
                "/audio/speech",
                json!({}),
                1,
                "audio/pcm",
                8
            )
            .await
            .is_err()
        );
        assert_eq!(requests(task).await.len(), 1);
    }
}

#[tokio::test]
async fn secret_is_loaded_once_and_cached_without_provider_calls() {
    use aws_sdk_secretsmanager::config::{Credentials as AwsCredentials, Region};
    let secret = json!({"SecretString":json!({"DEMO_TOKEN":"0".repeat(48),"OPENROUTER_API_KEY":" local-test-key "}).to_string()});
    let (url, task) = server(vec![(
        "/",
        200,
        "application/x-amz-json-1.1",
        secret.to_string().into_bytes(),
    )])
    .await;
    let config = aws_sdk_secretsmanager::Config::builder()
        .behavior_version_latest()
        .endpoint_url(url)
        .region(Region::new("us-east-2"))
        .credentials_provider(AwsCredentials::new(
            "local-access",
            "local-secret",
            None,
            None,
            "offline-test",
        ))
        .retry_config(RetryConfig::disabled())
        .build();
    let app = App {
        http: Client::new(),
        secrets: aws_sdk_secretsmanager::Client::from_conf(config),
        secret_arn: "synthetic-secret".into(),
        credentials: OnceCell::new(),
    };
    let first = app.credentials().await.unwrap();
    let second = app.credentials().await.unwrap();
    assert!(std::ptr::eq(first, second));
    assert_eq!(second.api_key, "local-test-key");
    let calls = requests(task).await;
    assert_eq!(calls.len(), 1);
    assert_eq!(calls[0]["SecretId"], "synthetic-secret");
}
