# Strands Frog

Turn a round Waveshare ESP32-S3 touchscreen into a pocket voice assistant with an animated pixel frog. Hold the top button to ask a question and release it to see and hear the answer. Double-tap to start or stop a longer recording and read the timestamped transcript. The Frog connects directly to the cloud over Wi-Fi after setup. This version keeps the complete original firmware, artwork and controls, and replaces the cloud Python service with Rust.

## What you need

- **Waveshare ESP32-S3-Touch-AMOLED-1.75C**, a USB-C data cable, and 2.4 GHz Wi-Fi. The build targets the **1.75C** board. [Waveshare hardware docs](https://docs.waveshare.com/ESP32-S3-Touch-AMOLED-1.75C) · [Amazon US, with battery](https://www.amazon.com/dp/B0GGY19TF9)
- ESP-IDF **5.5.5** with ESP32-S3 support, `uv`, the AWS CLI, Rust through `rustup`, Cargo Lambda and Zig. The commands below use Bash on macOS or Linux. [ESP-IDF setup](https://docs.espressif.com/projects/esp-idf/en/v5.5.5/esp32s3/get-started/index.html)
- An AWS account and an OpenRouter API key. The device uses your AWS endpoint and your OpenRouter account.

```sh
git clone --branch feature/rust-backend-only https://github.com/tmoreton/strands-frog.git
cd strands-frog
```

The cloud uses the [Strands Rust SDK and harness developer preview](https://github.com/strands-agents/harness-sdk/pull/6447), pinned to commit `9c5d95105a8660e78b166ca40a7ba99f8d67d0f9`. It is not a stable Rust release. The cloud directory pins Rust 1.100.1 and commits its Cargo lockfile.

On macOS, install the cloud build tools if needed:

```sh
curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh
. "$HOME/.cargo/env"
brew install cargo-lambda/tap/cargo-lambda zig
```

The build has been checked with Cargo Lambda 1.9.2 and Zig 0.17.1. [Cargo Lambda installation](https://www.cargo-lambda.info/guide/installation.html)

## 1. Deploy the voice endpoint

In one AWS Region, create a private S3 bucket and a Secrets Manager secret using the default Secrets Manager encryption key. Give the secret these two keys:

- `OPENROUTER_API_KEY` with your OpenRouter API key.
- `DEMO_TOKEN` with a device token you generate using `openssl rand -hex 32`. You’ll put the same token in the firmware in step 2.

From the repository root, run the commands below with your bucket name, secret ARN, and Region. Use a new S3 object key whenever you deploy a changed ZIP.

```sh
REGION=us-east-2
STACK=strands-frog-rust
BUCKET='your-private-artifact-bucket'
SECRET_ARN='your-secret-arn'
ARTIFACT_KEY="lambda/voice-$(date -u +%Y%m%dT%H%M%SZ).zip"

bash cloud/package.sh
aws s3 cp cloud/function.zip "s3://$BUCKET/$ARTIFACT_KEY" --region "$REGION"
aws cloudformation deploy \
  --region "$REGION" --stack-name "$STACK" \
  --template-file cloud/template.yaml --capabilities CAPABILITY_IAM \
  --parameter-overrides ArtifactBucket="$BUCKET" ArtifactKey="$ARTIFACT_KEY" SecretArn="$SECRET_ARN"
```

Copy the `VoiceUrl` output from the new Rust stack. Keeping it separate lets the previous endpoint remain available while you switch the firmware URL.

```sh
aws cloudformation describe-stacks --region "$REGION" --stack-name "$STACK" \
  --query 'Stacks[0].Outputs[?OutputKey==`VoiceUrl`].OutputValue' --output text
```

## 2. Build and flash the frog

Connect the device and set `PORT` to its USB serial port. Before the first flash, back up all 32 MB of the factory image and store the backup privately. The example port below is for macOS.

```sh
PORT=/dev/cu.usbmodem101
uvx --from 'esptool==5.6.0' esptool --chip esp32s3 --port "$PORT" \
  --before usb-reset read-flash 0 0x2000000 ../waveshare-factory.bin
cp firmware/main/cloud_settings.example.h firmware/main/cloud_settings.h
```

In `firmware/main/cloud_settings.h`, set `STRANDS_CLOUD_URL` to `VoiceUrl` and `STRANDS_DEVICE_TOKEN` to the same token in the AWS secret. Keep the header and built firmware private since the binary contains the device token.

```sh
. /path/to/esp-idf/export.sh
cd firmware
idf.py build
idf.py -p "$PORT" flash
```

For app updates after that first flash, use `idf.py -p "$PORT" app-flash` to write just the application.

To return to factory firmware, restore the backup from your own board. Run the command from the repository root.

```sh
uvx --from 'esptool==5.6.0' esptool --chip esp32s3 --port "$PORT" \
  --before usb-reset write-flash 0x0 ../waveshare-factory.bin
```

## 3. Join Wi-Fi and ask a question

1. While the frog shows **Wi-Fi setup**, connect it to your unlocked Mac with a USB-C data cable, or join the `Strands-Frog-…` network on your phone using the password shown on the frog. Stay on that network if your phone says there’s no internet.
2. Open `http://frog.local/` if the setup page doesn’t open automatically. If the name doesn’t resolve, use `http://192.168.7.1/` over USB or `http://192.168.4.1/` over Wi-Fi. Pick your 2.4 GHz network, enter its password, and tap **Save network**. You can add another network before leaving setup.
3. Tap **Connect** under **Saved networks**. Wait for the pixel frog to appear alone in the center of the screen. It blinks, hops, and flicks its tongue. Hold the top button, ask “How do wood frogs survive freezing in winter?”, then release. After **Listening** and **Thinking**, the answer appears under the frog.

If the frog returns to setup, use the password currently shown on the gadget and check the network credentials. To change networks, tap the lower button, swipe left twice to **Wi-Fi setup**, then tap **Open setup**. You can also hold the lower button for three seconds and release.

The Frog remembers up to five networks across restarts and deep sleep. Your existing Wi-Fi becomes the first saved network when you update this firmware. New networks are added as backups. In **Saved networks**, choose **Use first** to change the preferred network or **Forget** to remove one. Updating the password for the same network keeps its place in the list.

On wake, the Frog tries the preferred network, then the backups if a connection fails. It keeps retrying saved networks while awake, so you can enable your hotspot after waking it. After each unsuccessful round, the pause grows from 8 to 16 to 32 seconds, then stays at one minute until a connection succeeds. Once connected, it stays on that network until the connection drops or you put it to sleep.

To add an iPhone hotspot, turn on **Allow Others to Join** and **Maximize Compatibility** in **Settings → Personal Hotspot**, and keep that screen open while the Frog joins. Use the setup page from a Mac over USB or a second device. If you use the same iPhone for setup, manually save its hotspot name and password, tap **Connect**, then leave the Frog’s setup Wi-Fi and enable Personal Hotspot. [Apple hotspot guidance](https://support.apple.com/en-us/119837)

| Control | Action |
| --- | --- |
| Tap the idle screen | Pet the frog for hearts, a happy bounce, and a wink. Astronaut also sends a star around its helmet. |
| Swipe up on the idle screen | Feed the frog a fly. Watch it catch the fly with its tongue. |
| Swipe left or right on the idle screen | Switch between Classic, Wizard, Garden, Astronaut, Crown, and Knight |
| Hold the top button, then release | Talk and send a question |
| Double-tap the top button | Start or stop a long transcript |
| Tap the top button | Deep sleep when idle. During a long recording, turn off the screen and keep recording. |
| Tap the lower button | Open Settings from the frog. Press it again to go back to the frog from any Settings page. |
| Double-tap the lower button while idle | Deep sleep |
| Tap either button with the screen off | Wake the screen. After deep sleep, wait for Wi-Fi to reconnect. |

Settings opens on **Battery**, which shows the charge percentage in large type. Swipe left for **Volume**, then swipe left again for **Wi-Fi setup**. Swipe right to go back one page. In **Volume**, choose 0%, 30%, 55%, or 80%. At 0%, the reply appears on screen and ElevenLabs is skipped.

The display starts at 50% brightness and dims to 15% after 30 seconds without touch or button input. A touch or button restores brightness and performs its usual action. On battery power, the Frog enters deep sleep after two idle minutes. Recording, processing, and playback keep it awake. USB power keeps it awake for setup and development. The processor scales between 80 and 240 MHz, and audio clocks stop between uses.

## Your frog companion

Petting and feeding work offline and finish after a short animation. Swipe left or right to keep using all six costumes. The Frog answers with a playful, curious personality and can remember simple details you tell it, such as your name or a favorite hobby. Try “My favorite color is blue,” then ask “What is my favorite color?”

Follow-up questions include up to three recent successful question-and-answer pairs, shortened as needed to fit a 2 KB limit. This temporary conversation stays in RAM and clears on deep sleep or after five minutes without another successful reply. An accepted idle sleep request clears it before the hardware powers down. Explicit questions about an earlier chat get a fresh-chat clarification when no recent context is available. Long transcripts are not added to it. Try “Which planet is the smallest?” followed by “How big is it?”

Personal details, such as your name and preferences, use a separate AI-generated summary of up to 320 UTF-8 bytes, saved on the Frog across restarts and deep sleep. The same reply call updates this summary, so there is no extra AI request. It is limited, so details can be omitted or replaced over time. Say “forget our conversations” to clear both recent context and saved personal memory.

Replies default to one brief sentence, and [OpenRouter routing](https://openrouter.ai/docs/guides/routing/provider-selection) prioritizes provider latency for the same DeepSeek model. Short questions also use the [paid priority serving tier](https://openrouter.ai/docs/guides/features/service-tiers), with DeepSeek reasoning disabled. This tier has higher token prices than standard serving. The cloud package is a compiled Linux ARM64 Rust executable. Lambda retains 1,769 MB and the request and streaming deadlines prevent a stalled service from waiting indefinitely.

## Long transcription

Double-tap the top button to start a long recording, then double-tap it again to stop. If the screen is off, wake it with one tap first. Recording also stops at the one-hour limit. After the last clips finish processing, swipe up to read the timestamped transcript and tap **Next** when there are more pages.

Long transcription sends short audio clips to Whisper for English transcription, then saves the text on the Frog. Unavailable clips are marked with their elapsed time.

## How it works

The ESP32-S3 records audio and sends a WAV over HTTPS to API Gateway. The Rust Lambda authenticates the device and calls Whisper through OpenRouter. For a short question, the Strands Rust harness prompts DeepSeek and can send the reply to ElevenLabs for speech. The device displays the reply and animates the frog as it listens or speaks. Short questions include bounded recent conversation and a small saved summary of personal details.

`firmware/` holds the ESP-IDF application, Wi-Fi portal, and frog artwork. `cloud/` holds the Lambda function and CloudFormation template.

| File | Responsibility |
| --- | --- |
| [main.c](firmware/main/main.c) | Coordinate buttons, audio, Wi-Fi, and device power. |
| [board_ui.c](firmware/main/board_ui.c) | Draw the frog, handle touch gestures, and blank the display. |
| [conversation.c](firmware/main/conversation.c) | Keep bounded recent exchanges in RAM; clear on sleep or expiry. |
| [pet_memory.c](firmware/main/pet_memory.c) | Save the small personal-memory summary across restarts. |
| [main.rs](cloud/src/main.rs) | Validate HTTP requests and coordinate transcription, the Strands Rust harness, memory and speech. |

Run the cloud tests with the pinned Rust dependencies. Tests use local mock services and make no paid model calls:

```sh
cd cloud
cargo test --locked
cargo fmt --check
```

The firmware files are unchanged from `full-featured-v1`: the same six themes, animations, pet/feed gestures, button shortcuts, Settings, Wi-Fi/USB setup, transcripts and battery protections remain. Only the private cloud URL changes when flashing against the Rust endpoint.

The Wi-Fi portal includes the Strands Agents frog SVG. Its license and notice are in [firmware/assets](firmware/assets/README.md).
