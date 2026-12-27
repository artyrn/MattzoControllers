#pragma once

#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <DNSServer.h>
#include "PortalWifiStore.h"
#include "PortalAdmin.h"

// Never handle a station request with recovery privileges.
class RecoveryPortal {
public:
	void begin()
	{
		existing = store.load(network);
		hasAdmin = store.ready() && admin.load();
		hasNetwork = existing && hasAdmin;
		if (existing && !hasAdmin)
			Serial.println(F("Web: admin setup required; saved WiFi retained."));
		offlineSince = millis();
		if (!hasNetwork) {
			WiFi.disconnect(true);
			if (!existing)
				Serial.println(F("WiFi: no valid record; setup required."));
		} else {
			Serial.println(store.testing() ? F("WiFi: testing candidate.") : F("WiFi: saved network."));
			WiFi.setAutoReconnect(true);
			WiFi.begin(network.ssid, network.key);
		}

		uint8_t mac[6] = {};
		WiFi.macAddress(mac);
		snprintf(name, sizeof(name), "MTC4PF-%02X%02X", unsigned(mac[4]), unsigned(mac[5]));
		web.collectHeaders("Cookie");
		web.on("/login", HTTP_POST, [this]() { login(); });
		web.on("/logout", HTTP_POST, [this]() { logout(); });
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

		closeStation();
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

	// Called after MQTT and speed updates. The synchronous HTTP parser and
	// flash writes must never run during traction or a pending acceleration.
	void serveStation(bool stopped, bool brokerConnected)
	{
		if (active || !hasAdmin || !hasNetwork || restartPending || store.testing() ||
			WiFi.status() != WL_CONNECTED || WiFi.getMode() != WIFI_STA) {
			closeStation();
			return;
		}
		if (station && WiFi.localIP() != stationIP)
			closeStation();
		if (session[0] && uint32_t(millis() - sessionAt) >= 600000U)
			endSession();
		if (attempt != Login::None && uint32_t(millis() - ticketAt) >= 90000U) {
			admin.clear();
			attempt = Login::None;
			ticket[0] = 0;
		}
		if (!stopped) {
			if (station && !paused) {
				// Don't wait for a TCP flush while starting a motor.
				web.close();
				paused = true;
				discardPreview();
			}
			return;
		}
		if (!station || paused) {
			if (paused)
				web.client().stop();
			if (!station) {
				stationIP = WiFi.localIP();
				if (stationIP == IPAddress(0, 0, 0, 0))
					return;
				makeToken(loginCsrf);
				Serial.printf("Web: http://%s/ (admin login)\n", stationIP.toString().c_str());
			}
			web.begin();
			paused = false;
			station = true;
		}
		if (attempt == Login::Checking && admin.step()) {
			if (admin.matches()) {
				attempt = Login::Passed;
				failures = 0;
			} else {
				attempt = Login::Failed;
				lastFailure = millis();
				if (failures < 5)
					++failures;
			}
		}
		mqttOnline = brokerConnected;
		web.handleClient();
	}

private:
	bool paused = false;
	bool mqttOnline = false;
	IPAddress stationIP{0, 0, 0, 0};
	PortalAdmin admin;
	PortalAdmin::Record draftAdmin = {};
	bool hasAdmin = false;
	bool existing = false;
	bool keepWifi = false;
	bool updateAdmin = false;
	bool station = false;
	char session[33] = {};
	char ticket[33] = {};
	char loginCsrf[33] = {};
	uint32_t sessionAt = 0;
	uint32_t ticketAt = 0;
	uint32_t lastFailure = 0;
	uint8_t failures = 0;
	enum class Login { None, Checking, Passed, Failed };
	Login attempt = Login::None;

	void endSession()
	{
		discardPreview();
		session[0] = 0;
		token[0] = 0;
	}

	void closeStation()
	{
		if (!station)
			return;
		station = false;
		web.client().stop();
		web.close();
		endSession();
		admin.clear();
		attempt = Login::None;
		loginCsrf[0] = ticket[0] = 0;
		Serial.println(F("Web: LAN listener stopped."));
	}

	bool staRequest()
	{
		return station && !active && hasAdmin && hasNetwork &&
			WiFi.status() == WL_CONNECTED && WiFi.getMode() == WIFI_STA &&
			WiFi.localIP() == stationIP && web.client().localIP() == stationIP;
	}

	bool correctHost()
	{
		if (active)
			return localHost();
		const String dest = stationIP.toString();
		return dest.length() && (web.hostHeader() == dest || web.hostHeader() == dest + ":80");
	}

	bool cookie(const char *value)
	{
		if (!value[0])
			return false;
		const String &header = web.header("Cookie");
		// Exact single cookie. No substring, prefix or duplicate acceptance.
		return header.length() == 36 && !memcmp(header.c_str(), "sid=", 4) &&
			!memcmp(header.c_str() + 4, value, 32);
	}

	bool signedIn()
	{
		return staRequest() && cookie(session) && uint32_t(millis() - sessionAt) < 600000U;
	}

	void redirectHome()
	{
		web.sendHeader("Location", "/");
		web.send(303, "text/plain", "See /");
	}

	void login()
	{
		if (!allowed(false))
			return;
		if (!staRequest() || !correctHost() || web.method() != HTTP_POST ||
			!loginCsrf[0] || web.arg("csrf") != loginCsrf) {
			web.send(403, "text/plain", "Forbidden");
			return;
		}
		if (attempt == Login::Checking || (failures >= 5 &&
			uint32_t(millis() - lastFailure) < 60000U)) {
			error(429, F("Подождите минуту перед следующей попыткой входа."));
			return;
		}
		const String &password = web.arg("password");
		if (!PortalAdmin::valid(password)) {
			error(401, F("Неверный пароль администратора."));
			return;
		}
		admin.checkPassword(password);
		attempt = Login::Checking;
		ticketAt = millis();
		makeToken(ticket);
		// A pending ticket grants no access. Exchange it only after verification.
		String value = F("sid=");
		value += ticket;
		value += F("; HttpOnly; SameSite=Strict; Path=/");
		web.sendHeader("Set-Cookie", value);
		redirectHome();
	}

	void loginPage()
	{
		const bool own = cookie(ticket);
		if (own && attempt == Login::Passed) {
			endSession();
			makeToken(session);
			makeToken(token);
			sessionAt = millis();
			attempt = Login::None;
			ticket[0] = 0;
			String value = F("sid=");
			value += session;
			value += F("; HttpOnly; SameSite=Strict; Path=/");
			web.sendHeader("Set-Cookie", value);
			redirectHome();
			return;
		}
		String html = head(own && attempt == Login::Checking);
		html += F("<h1>Вход администратора</h1>");
		if (own && attempt == Login::Checking) {
			html += F("<p>Проверяем пароль…</p><a href='/'>Обновить</a>");
		} else {
			if (own && attempt == Login::Failed)
				html += F("<strong>Неверный пароль.</strong>");
			html += F("<p>Локальный HTTP без шифрования. Входите только в доверенной сети.</p>"
				"<form method=post action='/login'>");
			hidden(html, "csrf", loginCsrf);
			html += F("<label for=p>Пароль администратора</label>"
				"<input id=p type=password name=password autocomplete=current-password required maxlength=64>"
				"<button class=primary>Войти</button></form>");
		}
		sendHtml(200, html);
	}

	void logout()
	{
		if (!authorizedPost())
			return;
		if (!station) {
			web.send(403, "text/plain", "Forbidden");
			return;
		}
		endSession();
		admin.clear();
		attempt = Login::None;
		ticket[0] = 0;
		web.sendHeader("Set-Cookie", "sid=; HttpOnly; SameSite=Strict; Path=/; Max-Age=0");
		redirectHome();
	}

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
	ESP8266WebServer web{80};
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

	bool allowed(bool auth = true)
	{
		// Reject ambiguous cases during station recovery, including overlapping IPs.
		web.keepAlive(false);
		web.sendHeader("Cache-Control", "no-store");
		web.sendHeader("X-Frame-Options", "DENY");
		web.sendHeader("Referrer-Policy", "no-referrer");
		web.sendHeader("Content-Security-Policy", "default-src 'none'; style-src 'unsafe-inline'; form-action 'self'; frame-ancestors 'none'; base-uri 'none'");
		web.sendHeader("X-Content-Type-Options", "nosniff");
		if (apRequest())
			return true;
		if (!staRequest() || !correctHost()) {
			web.send(403, "text/plain", "Forbidden");
			return false;
		}
		if (auth && !signedIn()) {
			web.send(401, "text/plain", "Login required");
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
		if (web.method() != HTTP_POST || !correctHost() || !token[0] || web.arg("csrf") != token) {
			web.send(403, "text/plain", "Forbidden");
			return false;
		}
		return true;
	}

	void handlePage(bool root)
	{
		if (!allowed(false))
			return;
		if (web.method() != HTTP_GET) {
			web.send(404, "text/plain", "Not found");
			return;
		}
		if (station) {
			if (!root) {
				web.send(404, "text/plain", "Not found");
				return;
			}
			if (!signedIn()) {
				loginPage();
				return;
			}
			sessionAt = millis();
			settings();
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
		dest[0] = 0;
		if (!ESP.random(bytes, sizeof(bytes)))
			return;
		for (size_t i = 0; i < sizeof(bytes); ++i)
			snprintf(dest + 2 * i, 3, "%02x", unsigned(bytes[i]));
	}

	void discardPreview()
	{
		pending = false;
		confirmation[0] = 0;
		draft = {};
		draftAdmin = {};
		keepWifi = updateAdmin = false;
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
		// Scanning may disconnect STA. LAN users can enter an SSID manually.
		if (!active) {
			web.send(403, "text/plain", "AP only");
			return;
		}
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
		discardPreview();
		const bool keep = web.arg("keep") == "yes";
		const bool change = !hasAdmin || web.arg("change") == "yes";
		if ((keep && (!existing || !active || !change)) || (change && !active) ||
			(change && hasAdmin && !keep)) {
			web.send(403, "text/plain", "Forbidden");
			return;
		}
		const String &manual = web.arg("manual");
		const String &ssid = manual.length() ? manual : web.arg("network");
		const String &key = web.arg("key");
		Credentials next = {};
		if (keep && (ssid.length() || key.length())) {
			error(400, F("Чтобы оставить сеть, не вводите новое имя и пароль Wi-Fi."));
			return;
		}
		if (!keep && (ssid.length() > 32 || key.length() > 64 ||
			ssid.length() != strlen(ssid.c_str()) || key.length() != strlen(key.c_str()))) {
			error(400, F("Проверьте длину имени сети и пароля в байтах."));
			return;
		}
		if (!keep) {
			if (ssid.length())
				memcpy(next.ssid, ssid.c_str(), ssid.length());
			if (key.length())
				memcpy(next.key, key.c_str(), key.length());
		}
		if (!keep && !PortalWifiStore::valid(next)) {
			error(400, F("Нужно имя сети от 1 до 32 байт и пароль от 8 до 63 байт либо 64 шестнадцатеричные цифры."));
			return;
		}
		if (change) {
			const String &first = web.arg("admin");
			const String &second = web.arg("repeat");
			if (!PortalAdmin::valid(first) || first != second || first == "mtc4pf1234" ||
				first == key || (existing && first == network.key)) {
				error(400, F("Повторите отдельный пароль администратора: 12–64 байта, не пароль Wi-Fi."));
				return;
			}
			admin.prepare(first, draftAdmin);
			if (!draftAdmin.version) {
				error(503, F("Не удалось подготовить запись. Повторите попытку."));
				return;
			}
		}
		keepWifi = keep;
		updateAdmin = change;
		draft = next;
		pending = true;
		previewAt = millis();
		makeToken(confirmation);
		if (!confirmation[0]) {
			discardPreview();
			web.send(503, "text/plain", "Retry");
			return;
		}
		String html = head();
		html += F("<h1>Проверьте настройки</h1>");
		if (keepWifi) {
			html += F("<p>Оставить сохранённую сеть <strong><bdi>");
			escape(html, network.ssid);
			html += F("</bdi></strong> без изменений.</p>");
		} else {
			html += F("<p>Подключиться к <strong><bdi>");
			escape(html, draft.ssid);
			html += F("</bdi></strong> с указанным паролем.</p>");
		}
		if (updateAdmin)
			html += F("<p>Установить новый пароль администратора.</p>");
		html += F("<p>Если подключиться не удастся, через 30 секунд снова откроется точка доступа.</p>");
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
			if (!active || !hasAdmin || web.arg("restore") != "yes" || !store.canRestore()) {
				error(409, F("Нет подтверждения возврата к прежней сети."));
				return;
			}
		} else if (!pending || uint32_t(millis() - previewAt) >= 120000U ||
			!confirmation[0] || web.arg("confirm") != confirmation) {
			error(409, F("Подтверждение устарело. Выберите сеть заново."));
			return;
		}
		// The STA can reconnect while an HTTP request is being parsed.
		if (!(active ? apRequest() : signedIn())) {
			web.send(403, "text/plain", "Forbidden");
			return;
		}
		// On a blank board stage() initializes the FS. If the subsequent
		// admin write fails, the boot gate still prevents station access.
		const bool passwordOnly = keepWifi;
		bool ok = restore ? store.restore() : (passwordOnly || store.stage(draft));
		if (ok && !restore && updateAdmin) {
			ok = admin.save(draftAdmin);
			if (!ok)
				Serial.println(F("LFS: admin save failed."));
		}
		discardPreview();
		if (!ok) {
			if (passwordOnly)
				error(500, F("Ошибка записи пароля. Сохранённая сеть не менялась. Проверьте LittleFS через USB."));
			else
				error(500, F("Ошибка LittleFS. Контроллер не перезапущен. Пробная сеть могла быть записана. Проверьте строки LFS: через USB."));
			return;
		}
		if (passwordOnly)
			Serial.println(F("Web: admin saved; WiFi record unchanged."));
		endSession();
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
			"<title>MTC4PF | Настройки</title>");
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

	static void passwordFields(String &html)
	{
		html += F("<h2>Доступ по домашнему IP</h2><label for=admin>Новый пароль администратора</label>"
			"<input id=admin name=admin type=password autocomplete=new-password minlength=12 maxlength=64 required>"
			"<small>12–64 байта. Используйте отдельный уникальный пароль.</small>"
			"<label for=repeat>Повторите пароль администратора</label>"
			"<input id=repeat name=repeat type=password autocomplete=new-password minlength=12 maxlength=64 required>");
	}

	void settings()
	{
		String html = head(scanning);
		if (station) {
			html += F("<h1>Состояние контроллера</h1><p>Wi-Fi: <bdi>");
			escape(html, network.ssid);
			html += F("</bdi><br>IP: ");
			html += stationIP.toString();
			html += F("<br>MQTT: ");
			html += mqttOnline ? F("подключён") : F("нет связи");
			html += F("</p>");
			post(html, "/logout");
			html += F("<button>Выйти</button></form><h2>Сменить Wi-Fi</h2>"
				"<p>Локальный HTTP без шифрования. Настраивайте только в доверенной сети. "
				"Во время движения веб-интерфейс приостанавливается.</p>");
		} else {
			html += F("<h1>Настройка локомотива</h1><strong>Управление мотором заблокировано.</strong>");
			if (!hasAdmin && existing)
				html += F("<p>Wi-Fi уже сохранён. Задайте пароль администратора для входа по домашнему IP.</p>");
			else if (store.testing())
				html += F("<p>Новая сеть пока недоступна. Проверьте имя и пароль.</p>");
			else if (hasNetwork)
				html += F("<p>Домашняя сеть недоступна. Попытки подключения продолжаются.</p>");
			html += F("<p><small>Пароль точки общедоступен. Любой подключившийся может сменить сеть "
				"и пароль администратора. Настраивайте в доверенном месте.</small></p>");
		}
		if (scanning) {
			html += F("<p>Идёт поиск сетей…</p><a href='/'>Обновить</a>");
			sendHtml(200, html);
			return;
		}
		if (active) {
			post(html, "/scan");
			html += scanned ? F("<button>Обновить список сетей</button>") : F("<button>Найти сети</button>");
			html += F("</form>");
		}
		post(html, "/preview");
		if (active && existing && !hasAdmin) {
			html += F("<label><input style='width:auto' type=checkbox checked name=keep value=yes> "
				"Оставить сохранённую сеть</label><p><bdi>");
			escape(html, network.ssid);
			html += F("</bdi> · Пароль Wi-Fi повторять не нужно. Чтобы сменить сеть, снимите галочку.</p>");
		}
		const int count = active && scanned ? WiFi.scanComplete() : 0;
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
			html += F("</select>");
			if (shown > 0)
				html += F("<small>До 12 сетей. Имя, введённое вручную, заменяет выбор из списка.</small>");
		} else if (scanned) {
			html += F("<p>Список пуст. Введите имя вручную.</p>");
		}
		html += F("<label for=manual>Имя сети вручную</label>"
			"<input id=manual name=manual maxlength=32 autocapitalize=none spellcheck=false>"
			"<label for=key>Пароль Wi-Fi</label>"
			"<input id=key name=key type=password autocomplete=new-password minlength=8 maxlength=64>");
		if (active && !hasAdmin)
			passwordFields(html);
		html += F("<button class=primary>Проверить настройки</button></form>");
		if (active && hasAdmin) {
			post(html, "/preview");
			hidden(html, "keep", "yes");
			hidden(html, "change", "yes");
			passwordFields(html);
			html += F("<button>Сменить только пароль администратора</button></form>");
		}
		if (active && hasAdmin && store.canRestore()) {
			post(html, "/restore");
			html += F("<p><input style='width:auto' type=checkbox required id=prev name=restore value=yes> "
				"<label style='display:inline' for=prev>Отменить смену сети</label></p>"
				"<button>Вернуть прежнюю сеть и перезапустить</button></form>");
		}
		sendHtml(200, html);
	}
};
