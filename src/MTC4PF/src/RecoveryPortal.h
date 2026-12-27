#pragma once

#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <DNSServer.h>
#include "PortalWifiStore.h"

// The only HTTP listener in this step is bound to the recovery AP.
class RecoveryPortal {
public:
	void begin()
	{
		hasNetwork = store.load(network);
		offlineSince = millis();
		if (!hasNetwork) {
			WiFi.disconnect(true);
			Serial.println(F("WiFi: no valid record; setup required."));
		} else {
			Serial.println(store.testing() ? F("WiFi: testing candidate.") : F("WiFi: saved network."));
			WiFi.setAutoReconnect(true);
			WiFi.begin(network.ssid, network.key);
		}

		uint8_t mac[6] = {};
		WiFi.macAddress(mac);
		snprintf(name, sizeof(name), "MTC4PF-%02X%02X", unsigned(mac[4]), unsigned(mac[5]));
		web.on("/", HTTP_GET, [this]() { handlePage(true); });
		web.on("/scan", HTTP_POST, [this]() { scan(); });
		web.on("/preview", HTTP_POST, [this]() { preview(); });
		web.on("/save", HTTP_POST, [this]() { confirm(false); });
		web.on("/restore", HTTP_POST, [this]() { confirm(true); });
		web.onNotFound([this]() { handlePage(false); });
	}

	// Call only after the local stop on WiFi loss. While true, skip MQTT,
	// OTA and traction, including the iteration that turns off the AP.
	bool poll()
	{
		const uint32_t now = millis();
		if (restartPending) {
			if (uint32_t(now - savedAt) >= 1500U)
				ESP.restart();
			return true;
		}
		if (pending && uint32_t(now - previewAt) >= 120000U)
			discardPreview();
		finishScan();
		if (hasNetwork && WiFi.status() == WL_CONNECTED) {
			if (store.testing()) {
				if (WiFi.SSID() != network.ssid || !store.accept(network)) {
					Serial.println(F("WiFi: cannot commit candidate. Drive locked."));
					hasNetwork = false;
					WiFi.disconnect(true);
					return true;
				}
				Serial.println(F("WiFi: candidate committed."));
			}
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
			return store.testing(); // Never run MQTT or traction before candidate acceptance.

		if (!active && (!retrying || uint32_t(now - lastTry) >= 5000U)) {
			retrying = true;
			lastTry = now;
			// softAP preserves the station interface and its reconnect attempts.
			if (WiFi.softAP(name, "mtc4pf1234") &&
				WiFi.softAPConfig(ip, ip, IPAddress(255, 255, 255, 0))) {
				active = true;
				makeToken(token);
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
	using Credentials = PortalWifiStore::Credentials;
	PortalWifiStore store;
	Credentials network = {};
	Credentials draft = {};
	bool pending = false;
	bool restartPending = false;
	bool scanning = false;
	bool scanned = false;
	uint32_t previewAt = 0;
	uint32_t savedAt = 0;
	char token[33] = {};
	char confirmation[33] = {};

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
			discardPreview();
			token[0] = 0;
			scanned = false;
			if (!scanning)
				WiFi.scanDelete();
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

	bool allowed()
	{
		// Reject ambiguous cases during station recovery, including overlapping IPs.
		web.sendHeader("Cache-Control", "no-store");
		web.sendHeader("X-Frame-Options", "DENY");
		web.sendHeader("Referrer-Policy", "no-referrer");
		web.sendHeader("Content-Security-Policy", "default-src 'none'; style-src 'unsafe-inline'; form-action 'self'; frame-ancestors 'none'; base-uri 'none'");
		if (!apRequest()) {
			web.send(403, "text/plain", "Forbidden");
			return false;
		}
		return true;
	}

	bool apRequest()
	{
		return active && WiFi.status() != WL_CONNECTED && web.client().localIP() == ip &&
			!((WiFi.getMode() & WIFI_STA) && WiFi.localIP() == ip);
	}

	bool localHost()
	{
		const String &host = web.hostHeader();
		return host == "192.168.4.1" || host == "192.168.4.1:80";
	}

	bool authorizedPost()
	{
		if (!allowed())
			return false;
		if (web.method() != HTTP_POST || !localHost() || !token[0] || web.arg("csrf") != token) {
			web.send(403, "text/plain", "Forbidden");
			return false;
		}
		return true;
	}

	void handlePage(bool root)
	{
		if (!allowed())
			return;
		if (web.method() != HTTP_GET) {
			web.send(404, "text/plain", "Not found");
			return;
		}
		// Connectivity checks use different hosts and paths. Always send
		// them to our fixed address, never echo the requested host or URI.
		if (!root || !localHost()) {
			web.sendHeader("Location", "http://192.168.4.1/");
			web.send(302, "text/plain", "MTC4PF: http://192.168.4.1/");
			if (!seenRedirect) {
				seenRedirect = true;
				Serial.println(F("Captive portal: HTTP redirect."));
			}
			return;
		}
		settings();
	}

	static void makeToken(char (&dest)[33])
	{
		uint8_t bytes[16];
		ESP.random(bytes, sizeof(bytes));
		for (size_t i = 0; i < sizeof(bytes); ++i)
			snprintf(dest + 2 * i, 3, "%02x", unsigned(bytes[i]));
	}

	void discardPreview()
	{
		pending = false;
		confirmation[0] = 0;
		draft = {};
	}

	void finishScan()
	{
		if (!scanning || WiFi.scanComplete() == WIFI_SCAN_RUNNING)
			return;
		scanning = false;
		scanned = true;
		if (!active)
			WiFi.scanDelete();
		// The ESP8266 scan API can disconnect a station while it is joining.
		if (!hasNetwork)
			WiFi.enableSTA(false);
		else if (WiFi.status() != WL_CONNECTED)
			WiFi.begin(network.ssid, network.key);
	}

	void scan()
	{
		if (!authorizedPost())
			return;
		if (!scanning) {
			scanning = true;
			WiFi.scanNetworks(true, false);
			finishScan();
		}
		web.sendHeader("Location", "/");
		web.send(303, "text/plain", "Scanning");
	}

	void preview()
	{
		if (!authorizedPost())
			return;
		const String &manual = web.arg("manual");
		const String &ssid = manual.length() ? manual : web.arg("network");
		const String &key = web.arg("key");
		Credentials next = {};
		if (ssid.length() > 32 || key.length() > 64 ||
			ssid.length() != strlen(ssid.c_str()) || key.length() != strlen(key.c_str())) {
			error(400, F("Проверьте длину имени сети и пароля в байтах."));
			return;
		}
		memcpy(next.ssid, ssid.c_str(), ssid.length());
		memcpy(next.key, key.c_str(), key.length());
		if (!PortalWifiStore::valid(next)) {
			error(400, F("Нужно имя сети от 1 до 32 байт и пароль от 8 до 63 байт либо 64 шестнадцатеричные цифры."));
			return;
		}
		draft = next;
		pending = true;
		previewAt = millis();
		makeToken(confirmation);
		String html = head();
		html += F("<h1>Проверьте сеть</h1><p>Подключиться к <strong><bdi>");
		escape(html, draft.ssid);
		html += F("</bdi></strong> с новым паролем. Настройки MQTT и поезда останутся прежними.</p>"
			"<p>После перезапуска сеть контроллера исчезнет. Если подключиться не удастся, "
			"через 30 секунд она появится снова.</p>");
		post(html, "/save");
		hidden(html, "confirm", confirmation);
		html += F("<button>Сохранить и перезапустить</button></form>"
			"<p><a href='/'>Вернуться без сохранения</a></p>");
		sendHtml(200, html);
	}

	void confirm(bool restore)
	{
		if (!authorizedPost())
			return;
		if (restore) {
			if (web.arg("restore") != "yes" || !store.canRestore()) {
				error(409, F("Нет подтверждения возврата к прежней сети."));
				return;
			}
		} else if (!pending || uint32_t(millis() - previewAt) >= 120000U ||
			web.arg("confirm") != confirmation) {
			error(409, F("Подтверждение устарело. Выберите сеть заново."));
			return;
		}
		// The STA can reconnect while an HTTP request is being parsed.
		if (!apRequest()) {
			web.send(403, "text/plain", "Forbidden");
			return;
		}
		const bool ok = restore ? store.restore() : store.stage(draft);
		discardPreview();
		if (!ok) {
			error(500, F("Сохранить настройки не удалось. Контроллер не перезапущен. В USB-мониторе смотрите строки LFS: после нажатия кнопки."));
			return;
		}
		restartPending = true;
		web.send_P(200, PSTR("text/html; charset=utf-8"), PSTR(
			"<!doctype html><html lang=ru><meta charset=utf-8>"
			"<meta name=viewport content='width=device-width,initial-scale=1'>"
			"<title>MTC4PF</title><h1>Перезапуск</h1>"
			"<p>Если подключение не удастся, через 30 секунд снова выберите сеть контроллера.</p></html>"));
		savedAt = millis();
	}

	// Escape even the SSIDs obtained from beacons; never insert raw scan
	// strings into HTML, script, redirect URLs or HTTP headers.
	static void escape(String &html, const char *s)
	{
		while (*s) {
			switch (*s) {
			case '&': html += F("&amp;"); break;
			case '<': html += F("&lt;"); break;
			case '>': html += F("&gt;"); break;
			case '"': html += F("&quot;"); break;
			case '\'': html += F("&#39;"); break;
			default: html += *s;
			}
			++s;
		}
	}

	static String head(bool refresh = false)
	{
		String html;
		html.reserve(4096);
		html += F("<!doctype html><html lang=ru><head><meta charset=utf-8>"
			"<meta name=viewport content='width=device-width,initial-scale=1'>"
			"<title>MTC4PF | Wi-Fi</title>");
		if (refresh)
			html += F("<meta http-equiv=refresh content='3;url=/'>");
		html += F("<style>body{background:#15212c;color:#eff5fa;font:16px/1.45 system-ui;"
			"max-width:30rem;margin:5vh auto;padding:0 1rem 2rem;overflow-wrap:anywhere}"
			"h1{font-size:1.65rem;margin:.5em 0}strong{color:#ffc465}small{color:#bfd1de}"
			"label{display:block;margin:14px 0 4px}input,select,button{box-sizing:border-box;"
			"width:100%;font:inherit;border:1px solid #698195;border-radius:8px;"
			"color:inherit;background:#1e3142;padding:11px}"
			"button{margin-top:12px;cursor:pointer}button.primary{background:#a8e0d0;color:#10232c;"
			"font-weight:bold;border:none}a{color:#a8e0d0}bdi{white-space:pre-wrap}</style>"
			"</head><body><small>MTC4PF · 2,4 ГГц</small>");
		return html;
	}

	static void hidden(String &html, const char *field, const char *value)
	{
		// Only for tokens generated on the controller, not for credentials.
		html += F("<input type=hidden name=");
		html += field;
		html += F(" value='");
		html += value;
		html += F("'>");
	}

	void post(String &html, const char *path)
	{
		html += F("<form method=post autocomplete=off action='");
		html += path;
		html += F("'>");
		hidden(html, "csrf", token);
	}

	void sendHtml(int status, String &html)
	{
		html += F("</body></html>");
		if (!html.length()) {
			web.send(503, "text/plain", "Low memory");
			return;
		}
		web.send(status, "text/html; charset=utf-8", html);
	}

	void error(int status, const __FlashStringHelper *reason)
	{
		String html = head();
		html += F("<h1>Настройки не изменены</h1><p>");
		html += reason;
		html += F("</p><a href='/'>Вернуться к настройке</a>");
		sendHtml(status, html);
	}

	void settings()
	{
		String html = head(scanning);
		html += F("<h1>Подключение к Wi-Fi</h1><strong>Управление мотором заблокировано.</strong>");
		if (store.testing())
			html += F("<p>Новая сеть пока недоступна. Проверьте имя и пароль.</p>");
		else if (hasNetwork)
			html += F("<p>Домашняя сеть недоступна. Попытки подключения продолжаются.</p>");
		else
			html += F("<p>Настройте домашнюю сеть для этого локомотива.</p>");
		html += F("<p><small>Пароль точки доступа общедоступен. Любой подключившийся может "
			"изменить настройки. Настраивайте в доверенном месте.</small></p>");
		if (scanning) {
			html += F("<p>Идёт поиск сетей…</p><a href='/'>Обновить</a>");
			sendHtml(200, html);
			return;
		}
		post(html, "/scan");
		html += scanned ? F("<button>Обновить список сетей</button>") : F("<button>Найти сети</button>");
		html += F("</form>");
		post(html, "/preview");
		const int count = scanned ? WiFi.scanComplete() : 0;
		if (count > 0) {
			html += F("<label for=net>Доступные сети</label><select name=network id=net>"
				"<option value=''>Выберите сеть</option>");
			int shown = 0;
			for (int i = 0; i < count && shown < 12; ++i) {
				const String ssid = WiFi.SSID(i);
				if (!ssid.length() || ssid.length() > 32)
					continue;
				bool duplicate = false;
				for (int j = 0; j < i; ++j)
					if (WiFi.SSID(j) == ssid) {
						duplicate = true;
						break;
					}
				if (duplicate)
					continue;
				html += F("<option value='");
				escape(html, ssid.c_str());
				html += F("'>");
				escape(html, ssid.c_str());
				html += F("</option>");
				++shown;
			}
			html += F("</select><small>До 12 сетей. Нет нужной? Введите имя ниже.</small>");
		} else if (scanned) {
			html += F("<p>Список пуст. Введите имя вручную.</p>");
		}
		html += F("<label for=manual>Имя сети вручную</label>"
			"<input id=manual name=manual maxlength=32 autocapitalize=none spellcheck=false>"
			"<small>Введённое имя заменяет выбор из списка.</small>"
			"<label for=key>Пароль Wi-Fi</label>"
			"<input id=key name=key type=password autocomplete=new-password required minlength=8 maxlength=64>"
			"<button class=primary>Проверить настройки</button></form>");
		if (store.canRestore()) {
			post(html, "/restore");
			html += F("<p><input style='width:auto' type=checkbox required id=prev name=restore value=yes> "
				"<label style='display:inline' for=prev>Отменить смену сети</label></p>"
				"<button>Вернуть прежнюю сеть и перезапустить</button></form>");
		}
		sendHtml(200, html);
	}
};
