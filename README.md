# Chat Coding · ESP-Mosaico × ESP-Claw

English · [简体中文](./README_CN.md)

> “Make me a dice app. When I shake my Mosaico, roll a die on the screen.”

Give it a couple of rolls. What would make the next round more fun? Two players competing for the higher score? Fireworks when you roll a six? Go back to the same chat and tell Claw the new rules.

**Chat Coding** lets you build apps for **ESP-Mosaico** by typing or speaking. Built on top of the open-source [ESP-Claw](https://github.com/espressif/esp-claw) framework, the on-device agent uses an online LLM to write Lua apps that live on your board and open directly from the touchscreen—no rebuilding or reflashing required.

## Relationship with ESP-Claw

This branch is the **ESP-Mosaico Chat Coding** edition built directly on the upstream **ESP-Claw** repository.

### What is shared with ESP-Claw

- **Core agent & runtime**: full reuse of the Rust Agent Core (`agent-framework/`), isolated Lua 5.5 workflow runtime, and ESP-IDF native services (Event Router, Scheduler, IM Gateway, Web Console, App Registry, MCP Server/Client, Skills Lab integration).
- **Desktop & extensibility**: retains ESP-Claw's multi-board architecture, runtime `system_ui` scene themes (`classic`, `clock`, `reef`, custom `themes/` packages), `image_gen` integration, and standard Lua App / Skill package formats.
- **Unified `SYSTEM` layout**: keeps the read-only FATFS `/system` image shared across all boards so existing tooling, Skills, and Apps stay compatible.

### What is added or tailored for ESP-Mosaico

| Area | Upstream ESP-Claw | ESP-Mosaico Chat Coding (this branch) |
| --- | --- | --- |
| **Voice & wake word** | Extensible audio & Lua runtime | Integrates **Xiaozhi voice** (`lua_module_xiaozhi`) with full-screen chat panel, physical **AI** key, local “你好小智” wake word (“我在” prompt), shared persistent Claw sessions, and `agent` / `apps` voice MCP tools |
| **Built-in Apps & subboards** | Generic sample Apps (`app_store`, `flappybird`, etc.) | Bundles **Pixel Studio (`pixel_studio`)** for the 8×8 WS2812 matrix and **Subboard Lab (`edu_hub` + 10 `edu_*` Apps)** with automatic slot detection and firmware-verified foreground handoffs |
| **Onboarding & dev workflow** | Web Console + standard MCP server | Adds the **WeChat Lua App** for on-device QR linking, **Trial LLM** device-authenticated preset support, and Mosaico live hardware probes / incremental App deployment (`docs/mcp/`, `tools/mcp_device/`) |
| **Storage & recovery** | Flash FATFS or SD card `DATA` | Places writable `DATA` on onboard external **SPI NAND (LittleFS)** while keeping read-only FATFS `SYSTEM`, integrated with **Vibe Mode / ESP-Iris** install and recovery |

## Get started

You’ll need an **ESP-Mosaico**, Wi-Fi with internet access, and a phone or computer. The dice app uses the built-in screen and motion sensor. No expansion modules are required. You can use text chat without pairing Xiaozhi.

1. **Run Chat Coding.** If you have a six-digit installation code, power off the board, hold the power button to enter Vibe Mode, connect to Wi-Fi, tap **Download**, and enter the code. See the [Mosaico installation guide](https://mosaico.ai/en/guide/install).
2. **Tap the lobster on the home screen.** If you see **Hotspot**, scan the QR code to join the device hotspot. Open the address on the screen, enter your Wi-Fi details under **Basic Settings**, and save. Skip this step if the board is already online.
3. **Open web chat.** Connect your phone or computer to the same local network as the board. The QR code behind the lobster now opens web chat. Scan it again or visit `http://<device-ip>/` in a browser.
4. **Check your model.** Trial is the default on first setup. Boards provisioned for device authentication can use `device-chat` directly. If authentication fails, open **LLM** and choose a model that supports tool calling, enter your own API key, and save.

## Build Shake Dice

Send this prompt in web chat.

> Create an app called Shake Dice and add it to the launcher. Draw a white die with black dots in the center of the screen. Each shake should roll a random number from 1 to 6. Count a continuous shake as one roll. Let me tap the screen to roll, too.

When Claw confirms the app is ready, swipe left from home and tap **Shake Dice**. Tap the screen once, then gently shake the board. Check that both actions roll the die.

Swipe up from the bottom edge to exit the app. Continue in **the same chat** with this request.

> Turn Shake Dice into a two-player game. Red and Blue take turns rolling. Keep both scores on screen. After both players roll, show the winner. Play another round if they tie.

Reopen the app after the update. You create Shake Dice through chat, so the design and behavior depend on the model. If one shake triggers several rolls, tell Claw, “Wait until the board is still before allowing another roll.”

## Talk with Xiaozhi voice

1. Tap **小智** (**AI** on compact screens) on the home screen, or briefly press the **AI** button. The first time, scan the pairing QR code, sign in, select **Add device**, and enter the activation code on the display.
2. When you see **Linked**, tap **Start talking**. Wait for **Listening**, then try saying “Ask Claw to make a countdown timer that flashes the screen three times when time runs out.”
3. Building an app can take a little while. Ask “Is my last task finished?” to check progress. Review and confirm any permission requests on the device.

Tap **End chat** or briefly press the **AI** button to end the conversation. After your first manual conversation, you can say “你好小智” (Nǐ hǎo Xiǎozhì) while the board is idle if wake-word detection is enabled.

## Try the built-in apps

- **Pixel Studio (`pixel_studio`)**: swipe left from home and tap the Christmas tree icon. Draw a pixel heart on the screen or try the gravity hourglass by tilting the board. Connect an optional **8×8 WS2812 LED matrix** to mirror your design on real LEDs, or ask Xiaozhi “Switch the matrix to a rainbow effect and set brightness to twenty percent.”
- **Subboard Lab (`edu_hub`)**: open **子板实验室** from the launcher or ask Xiaozhi to open it. Insert supported education subboards into the left or right expansion slot to automatically detect and launch the matching interactive lab App.

## Data and privacy

Apps run on the board. Code generation uses your configured model service. The board detects the wake word locally and uses the Xiaozhi service for voice conversations. The web console can access device files and settings. Use it only on a trusted network and keep it off the public internet.

## Learn more

[Web and voice settings](./docs/src/content/docs/en/guides/web-console.mdx) · [Apps guide](./docs/src/content/docs/en/guides/create-apps.mdx) · [MCP workflow](./docs/mcp/workflow.md) · [Board and expansion modules](./application/edge_agent/boards/espressif/esp_mosaico/README.md) · [Pixel Studio source](./application/edge_agent/boards/espressif/esp_mosaico/fatfs_image/apps/pixel_studio/) · [Subboard Lab source](./application/edge_agent/boards/espressif/esp_mosaico/fatfs_image/apps/edu_hub/)

[Docs](https://esp-claw.com/en/get-started/) · [Build from Source](https://esp-claw.com/en/develop/build-from-source/) · [Contributing](./CONTRIBUTING.md) · [Security](./SECURITY.md) · [Apache-2.0 license](./LICENSE)
