# Chat Coding · Make a wish on ESP-Mosaico

English · [简体中文](./README_CN.md)

> “Make me a dice app. When I shake my Mosaico, roll a die on the screen.”

Give it a couple of rolls. What would make the next round more fun? Two players competing for the higher score? Fireworks when you roll a six? Go back to the same chat and tell Claw the new rules.

**Chat Coding** lets you build apps for ESP-Mosaico by typing or speaking. The [ESP-Claw](https://github.com/espressif/esp-claw) agent on the board uses an online model to write Lua code. Your apps stay on the device, ready to open from the touchscreen. You can change the rules without rebuilding or flashing the firmware.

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

## Make a wish with Xiaozhi voice

1. Tap **Make a wish** on the home screen. The first time, scan the pairing QR code, sign in, select **Add device**, and enter the activation code on the display.
2. When you see **Linked**, tap **Make a wish** again. Wait for **Listening**, then try saying “Ask Claw to make a countdown timer that flashes the screen three times when time runs out.”
3. Building an app can take a little while. Ask “Is my last task finished?” to check progress. Review and confirm any permission requests on the device.

Tap **End chat** or briefly press the **AI** button to end the conversation. After your first manual conversation, you can say “你好小智” (Nǐ hǎo Xiǎozhì) while the board is idle if wake-word detection is enabled.

## Try the built-in Pixel Studio

Swipe left from home and tap the Christmas tree icon to open **Pixel Studio (像素工坊·灯板)**. You can start right away. Draw a pixel heart on the screen, or open the gravity hourglass (重力沙漏) and tilt the board to watch the grains slide downhill.

Connect an optional **8×8 WS2812 LED matrix** to light up your design on real LEDs. Once Xiaozhi is paired, try saying “Switch the matrix to a rainbow effect and set brightness to twenty percent.”

## Data and privacy

Apps run on the board. Code generation uses your configured model service. The board detects the wake word locally and uses the Xiaozhi service for voice conversations. The web console can access device files and settings. Use it only on a trusted network and keep it off the public internet.

## Learn more

[Web and voice settings](./docs/src/content/docs/en/guides/web-console.mdx) · [Board and expansion modules](./application/edge_agent/boards/espressif/esp_mosaico/README.md) · [Pixel Studio source](./application/edge_agent/boards/espressif/esp_mosaico/fatfs_image/apps/pixel_studio/) · [Apache-2.0 license](./LICENSE)

[Docs](https://esp-claw.com/en/get-started/) · [Build from Source](https://esp-claw.com/en/develop/build-from-source/) · [Contributing](./CONTRIBUTING.md) · [Security](./SECURITY.md)
