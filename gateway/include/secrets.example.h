// secrets.example.h - copy this file to secrets.h and fill in your values.
// secrets.h is in .gitignore: NEVER commit real passwords or tokens.
#pragma once

// Wi-Fi (use the phone hotspot on demo day)
#define WIFI_SSID "your-hotspot"
#define WIFI_PASSWORD "your-password"

// NETPIE 2020 device credentials (Device -> Key)
#define NETPIE_CLIENT_ID "xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx"
#define NETPIE_TOKEN "your-device-token"
#define NETPIE_SECRET "your-device-secret"

// Root CA of mqtt.netpie.io in PEM format, for verified TLS (E5).
// The root (USERTrust RSA) is ready in netpie_root_ca.h. To verify the server:
//   #include "netpie_root_ca.h"
//   #define NETPIE_ROOT_CA NETPIE_ROOT_CA_PEM
// Leave empty ("") to encrypt without certificate verification (weaker, but
// less heap during the TLS handshake; this is what the deployed gateway uses).
#define NETPIE_ROOT_CA ""

// Telegram bot (talk to @BotFather to create one, then get your chat id)
#define TELEGRAM_BOT_TOKEN "123456:ABC..."
#define TELEGRAM_CHAT_ID "123456789"

// Discord webhook (Server settings -> Integrations -> Webhooks -> Copy Webhook URL).
// Leave "" to disable. The URL is a secret: anyone with it can post to the channel.
#define DISCORD_WEBHOOK_URL ""
// Optional second webhook (another channel): all readings every DISCORD_READINGS_MS (60 s).
#define DISCORD_READINGS_URL ""

// Password for OTA firmware upload (E6)
#define OTA_PASSWORD "change-me"
