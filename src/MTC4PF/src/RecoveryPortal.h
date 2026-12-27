#pragma once

#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <DNSServer.h>

// MTC4PF only. This first step serves a diagnostic page, never credentials.
// Use the existing compile-time STA configuration until storage is available.
class RecoveryPortal {
public:
	void begin(const char *ssid)
	{
		hasNetwork = ssid && *ssid;
		offlineSince = millis();
		if (!hasNetwork)
			WiFi.enableSTA(false);
		else
			WiFi.setAutoReconnect(true);

		uint8_t mac[6] = {};
		WiFi.macAddress(mac);
		snprintf(name, sizeof(name), "MTC4PF-%02X%02X", unsigned(mac[4]), unsigned(mac[5]));
		web.on("/", HTTP_GET, [this]() { handlePage(true); });
		web.onNotFound([this]() { handlePage(false); });
	}

	// Call only after the local stop on WiFi loss. While true, skip MQTT,
	// OTA and traction, including the iteration that turns off the AP.
	bool poll()
	{
		const uint32_t now = millis();
		if (hasNetwork && WiFi.status() == WL_CONNECTED) {
			waiting = false;
			retrying = false;
			if (active || (WiFi.getMode() & WIFI_AP)) {
				closePortal();
				return true;
			}
			return false;
		}

		if (!waiting) {
			waiting = true;
			offlineSince = now;
		}
		if (hasNetwork && uint32_t(now - offlineSince) < 30000U)
			return false; // Normal offline processing, including status LED.

		if (!active && (!retrying || uint32_t(now - lastTry) >= 5000U)) {
			retrying = true;
			lastTry = now;
			// softAP preserves the station interface and its reconnect attempts.
			if (WiFi.softAP(name, "mtc4pf1234") &&
				WiFi.softAPConfig(ip, ip, IPAddress(255, 255, 255, 0))) {
				active = true;
				web.begin();
				// Only answer DNS while serving the recovery AP. No forwarding.
				dns.setTTL(0);
				dnsRunning = dns.start(53, "*", ip);
				seenRedirect = false;
				Serial.println(dnsRunning ? F("Captive portal: DNS started.")
					: F("Captive portal: DNS failed; use http://192.168.4.1/"));
				Serial.printf("Recovery AP: %s  http://192.168.4.1/\n", name);
			} else {
				Serial.println(F("Recovery AP failed; retry in 5 s."));
				WiFi.enableAP(false);
			}
		}
		if (active) {
			if (dnsRunning)
				dns.processNextRequest();
			web.handleClient();
		}
		return true;
	}

private:
	const IPAddress ip{192, 168, 4, 1};
	ESP8266WebServer web{ip, 80};
	DNSServer dns;
	bool dnsRunning = false;
	bool seenRedirect = false;
	char name[sizeof("MTC4PF-FFFF")] = {};
	bool hasNetwork = false;
	bool active = false;
	bool waiting = true;
	bool retrying = false;
	uint32_t offlineSince = 0;
	uint32_t lastTry = 0;

	void closePortal()
	{
		if (active) {
			dns.stop();
			dnsRunning = false;
			web.client().stop();
			web.close();
			active = false;
			Serial.println(F("Recovery web server stopped."));
		}
		// Keep the drive locked if switching off the AP fails.
		if (!WiFi.enableAP(false))
			Serial.println(F("Could not disable recovery AP; drive locked."));
	}

	void handlePage(bool root)
	{
		// No settings or control endpoints. Never grant STA access based
		// solely on the fact that the AP is enabled.
		if (!active || WiFi.status() == WL_CONNECTED || web.client().localIP() != ip) {
			web.send(403, "text/plain", "Forbidden");
			return;
		}
		web.sendHeader("Cache-Control", "no-store");
		if (web.method() != HTTP_GET) {
			web.send(404, "text/plain", "Not found");
			return;
		}
		// Connectivity checks use different hosts and paths. Always send
		// them to our fixed address, never echo the requested host or URI.
		const String &host = web.hostHeader();
		if (!root || (host.length() && host != "192.168.4.1" && host != "192.168.4.1:80")) {
			web.sendHeader("Location", "http://192.168.4.1/");
			web.send(302, "text/plain", "MTC4PF: http://192.168.4.1/");
			if (!seenRedirect) {
				seenRedirect = true;
				Serial.println(F("Captive portal: HTTP redirect."));
			}
			return;
		}
		web.send_P(200, PSTR("text/html; charset=utf-8"), PSTR(
			"<!doctype html><html lang=ru><meta charset=utf-8>"
			"<meta name=viewport content='width=device-width,initial-scale=1'>"
			"<title>MTC4PF | Wi-Fi</title>"
			"<style>body{background:#15212c;color:#eff5fa;font:17px/1.5 system-ui;"
			"max-width:32rem;margin:10vh auto;padding:0 1.2rem}"
			"h1{font-size:1.6rem}strong{color:#ffc465}small{color:#bfd1de}</style>"
			"<body><small>MTC4PF</small><h1>Нет подключения к Wi-Fi</h1>"
			"<p><strong>Управление мотором заблокировано.</strong></p>"
			"<p>Это страница проверки. Изменение настроек пока недоступно.</p>"
			"<small>Пароль точки доступа общедоступен.</small></body></html>"));
	}
};
