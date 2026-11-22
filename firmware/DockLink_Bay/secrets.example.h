// secrets.example.h - template for secrets.h. THIS one is safe to share/submit, it has no real values.
// to use: copy it to secrets.h (same folder) and fill in the real values there.
// secrets.h never gets shared: not to talar, not in the submission zip, not in a screenshot.
// each client (bay1, server, dashboard) has its own broker username, so a leaked password only exposes
// one client and i can delete just that user in the emqx console (access control -> authentication).
#pragma once

// wifi: my iphone hotspot. needs "maximize compatibility" ON (that forces 2.4 ghz, the esp32 can't see 5 ghz)
#define WIFI_SSID     "your-hotspot-name"
#define WIFI_PASSWORD "your-hotspot-password"

// emqx serverless broker: the "address" from the deployment's overview page (no "mqtts://", no port)
#define MQTT_HOST     "xxxxxxxx.ala.us-east-1.emqxsl.com"
// the bay1 user from the emqx console (access control -> authentication)
#define MQTT_USER     "bay1"
#define MQTT_PASSWORD "your-bay1-password"
