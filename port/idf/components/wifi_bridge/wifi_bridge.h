#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// Joins the configured AP through the on-board ESP32-C6 (ESP-Hosted/SDIO) and
// starts a TCP server that will carry the MSP stream for the App's TCP
// transport. Returns immediately; connection happens in the background.
void wifi_bridge_start(void);
bool wifi_bridge_has_ip(void);
int wifi_bridge_client_fd(void);
int wifi_bridge_listener_state(void);
int wifi_bridge_last_error(void);
unsigned wifi_bridge_attempts(void);

#ifdef __cplusplus
}
#endif
