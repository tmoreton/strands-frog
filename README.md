# Strands Frog: minimal Rust starter

A small voice assistant for the **Waveshare ESP32-S3-Touch-AMOLED-1.75C**. Hold the top button, ask a question, and release it. The Frog sends the recording directly over Wi-Fi to a Rust cloud service, then displays and optionally speaks the answer. A computer is needed to build and flash it; the finished device uses Wi-Fi on its own.

This is the simple version for the first video: one frog, one saved Wi-Fi network, and one question at a time. The complete pet with themes, feeding, conversation memory, USB setup and long transcripts is preserved at [full-featured-v1](https://github.com/tmoreton/strands-frog/tree/full-featured-v1).

The cloud uses the **Strands Rust SDK and harness developer preview**, pinned to commit `9c5d95105a8660e78b166ca40a7ba99f8d67d0f9`. This implementation comes from [the upstream Rust PR](https://github.com/strands-agents/harness-sdk/pull/6447), with examples in [the Rust documentation PR](https://github.com/arronbailiss/harness-sdk/pull/1). It has not been published as a stable Rust release.

## What you need

- [Waveshare ESP32-S3-Touch-AMOLED-1.75C, with battery](https://www.amazon.com/dp/B0GGY19TF9), a USB-C data cable and 2.4 GHz Wi-Fi. Other board models have different wiring.
- ESP-IDF **5.5.5**, the AWS CLI, Rust, Cargo Lambda, Zig, `uv` and `zip`.
- An authenticated AWS account and an OpenRouter API key. The cloud uses OpenRouter for Whisper transcription, DeepSeek answers and ElevenLabs speech.

```sh
git clone --branch starter/minimal-frog https://github.com/tmoreton/strands-frog.git
cd strands-frog
```

On macOS, install [Rust](https://rust-lang.org/tools/install/) and the [Cargo Lambda tools](https://www.cargo-lambda.info/guide/installation.html) if they are not already available:

```sh
curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh
. "$HOME/.cargo/env"
brew install cargo-lambda/tap/cargo-lambda zig
```

The cloud directory pins Rust 1.100.1. The package was checked with Cargo Lambda 1.9.2 and Zig 0.17.1. Install [ESP-IDF 5.5.5](https://docs.espressif.com/projects/esp-idf/en/v5.5.5/esp32s3/get-started/index.html) separately for the board build.

## 1. Deploy the cloud service

Create a private S3 artifact bucket and a Secrets Manager secret in the same AWS Region. Use the default Secrets Manager encryption key. The secret needs two fields:

- `OPENROUTER_API_KEY`: your OpenRouter key.
- `DEMO_TOKEN`: a device token generated with `openssl rand -hex 32`.

Build the ARM64 Lambda package, then deploy it in its own stack. Use a new artifact key for each update.

```sh
REGION=us-east-2
BUCKET='your-private-artifact-bucket'
SECRET_ARN='your-secret-arn'
ARTIFACT_KEY="lambda/frog-$(date -u +%Y%m%dT%H%M%SZ).zip"

bash cloud/package.sh
aws s3 cp cloud/function.zip "s3://$BUCKET/$ARTIFACT_KEY" --region "$REGION"
aws cloudformation deploy \
  --region "$REGION" --stack-name strands-frog-starter \
  --template-file cloud/template.yaml --capabilities CAPABILITY_IAM \
  --parameter-overrides ArtifactBucket="$BUCKET" ArtifactKey="$ARTIFACT_KEY" SecretArn="$SECRET_ARN"

aws cloudformation describe-stacks --region "$REGION" --stack-name strands-frog-starter \
  --query 'Stacks[0].Outputs[?OutputKey==`VoiceUrl`].OutputValue' --output text
```

Copy the `VoiceUrl` output for the firmware configuration.

## 2. Back up, build and flash

Connect the board using its USB data cable. Set `PORT` to its serial device. Before your first custom flash, back up **all 32 MB** and keep the file privately.

```sh
PORT=/dev/cu.usbmodem101
uvx --from 'esptool==5.6.0' esptool --chip esp32s3 --port "$PORT" \
  --before usb-reset read-flash 0 0x2000000 ../waveshare-factory.bin
cp firmware/main/cloud_settings.example.h firmware/main/cloud_settings.h
```

Set `STRANDS_CLOUD_URL` to your `VoiceUrl` and `STRANDS_DEVICE_TOKEN` to the matching `DEMO_TOKEN`. Keep this header and compiled firmware private: they contain the device token.

```sh
. /path/to/esp-idf/export.sh
cd firmware
idf.py build
idf.py -p "$PORT" flash
```

For later app updates, use `idf.py -p "$PORT" app-flash`.

## 3. Connect Wi-Fi and talk

1. On your phone, **join the `Frog-Setup-…` Wi-Fi network shown on the Frog**. Its password is `frogpond`. Stay connected when your phone reports that this network has no internet.
2. While connected to that network, open **http://192.168.4.1/**. Enter your 2.4 GHz Wi-Fi name and password, then tap **Save and connect**. The Frog restarts and joins that network.
3. Reconnect your phone to its usual Wi-Fi. When the Frog is connected, hold its top button and ask a short question such as “How do wood frogs survive winter?” Release the button to send it.

| Physical control | Action |
| --- | --- |
| Hold top, then release | Record and send a question, up to 10 seconds. |
| Short tap top while idle | Deep sleep. |
| Tap either button after sleep | Wake; wait for Wi-Fi to reconnect. |
| Short tap lower while idle | Toggle speech on or off. Muted replies show text and skip ElevenLabs. |
| Hold lower for three seconds, then release | Open Wi-Fi setup to replace the saved network. |

Wi-Fi setup uses the direct IP address above. It has no USB networking or automatic network scan. Network names are case sensitive. An iPhone hotspot works as the saved network when **Maximize Compatibility** is enabled.

The display starts at 50% brightness and dims to 15% after 30 idle seconds. On battery, it enters deep sleep after two idle minutes, including during Wi-Fi setup. Wake it to continue setup. USB power keeps it awake for development. Audio clocks stop between uses, and the CPU scales between 80 and 240 MHz. The starter stores its settings separately from the full Frog build.

## Read the code

| File | What it does |
| --- | --- |
| [main.c](firmware/main/main.c) | Buttons, microphone, speaker, Wi-Fi connection and power management. |
| [board_ui.c](firmware/main/board_ui.c) | One pixel frog, status, scrollable replies and display power. |
| [wifi_setup.c](firmware/main/wifi_setup.c) | A Wi-Fi access point and a form that saves one network. |
| [voice_client.c](firmware/main/voice_client.c) | Send WAV over authenticated HTTPS; read text and optional PCM audio. |
| [main.rs](cloud/src/main.rs) | Authenticate, transcribe, call the Rust Strands harness and synthesize speech. |

Each question creates a fresh agent with tools, sessions and memory disabled. The prompt asks for a brief frog-like answer. There is no conversation history in this starter. The existing priority serving, disabled reasoning and latency routing settings are retained; priority serving has higher token prices than standard serving.

## Verify and switch versions

Cloud tests use local mock HTTP servers, not paid model APIs:

```sh
cd cloud
cargo test --locked
cargo fmt --check
```

The firmware build checks the ESP32-S3 target and pinned board dependencies. Its small I2S driver patch is kept because the board's unused audio clocks otherwise remain active. Start with `voice_worker` in `main.c` to follow the record, upload, display and playback sequence.

To inspect the full version, use `git switch --detach full-featured-v1`. Build it with its own README instructions. To return here, use `git switch starter/minimal-frog`. Both builds preserve the factory flash layout; switching source versions alone does not flash the device.

To restore the original Waveshare firmware, write your own factory backup from the repository root:

```sh
uvx --from 'esptool==5.6.0' esptool --chip esp32s3 --port "$PORT" \
  --before usb-reset write-flash 0x0 ../waveshare-factory.bin
```
