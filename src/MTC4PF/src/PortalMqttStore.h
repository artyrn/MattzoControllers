#pragma once

#include <LittleFS.h>
#include <cstring>
#include <stddef.h>

// A separate record: changing the broker cannot stage a Wi-Fi trial.
class PortalMqttStore {
public:
	struct Endpoint {
		char host[64];
		uint16_t port;

		bool same(const Endpoint &other) const
		{
			return port == other.port && !strcmp(host, other.host);
		}
	};

	enum class Source { Firmware, Saved, Invalid };

	static bool parse(const String &host, const String &port, Endpoint &out)
	{
		if (!host.length() || host.length() >= sizeof(out.host) ||
			host.length() != strlen(host.c_str()) || !validHost(host.c_str()) ||
			!port.length() || port.length() > 5)
			return false;
		uint32_t n = 0;
		for (size_t i = 0; i < port.length(); ++i) {
			const char c = port.c_str()[i];
			if (c < '0' || c > '9')
				return false;
			n = n * 10 + unsigned(c - '0');
		}
		if (!n || n > 65535)
			return false;
		out = {};
		memcpy(out.host, host.c_str(), host.length());
		out.port = uint16_t(n);
		return true;
	}

	static Source load(bool mounted, const char *fallback, int port, Endpoint &out)
	{
		out = {};
		if (!mounted)
			return Source::Invalid;
		if (LittleFS.exists(path()))
			return read(path(), out) ? Source::Saved : Source::Invalid;
		if (!fallback || port < 1 || port > 65535 || !validHost(fallback))
			return Source::Invalid;
		strcpy(out.host, fallback);
		out.port = uint16_t(port);
		return Source::Firmware;
	}

	static bool save(const Endpoint &next)
	{
		if (!next.port || !validHost(next.host))
			return false;
		Record record = {};
		record.version = 1;
		record.endpoint = next;
		record.check = checksum(record);
		const char *tmp = "/mqtt.tmp";
		File file = LittleFS.open(tmp, "w");
		if (!file)
			return false;
		const size_t written = file.write(reinterpret_cast<const uint8_t *>(&record), sizeof(record));
		file.close();
		Endpoint verify = {};
		if (written != sizeof(record) || !read(tmp, verify) || !next.same(verify) ||
			!LittleFS.rename(tmp, path())) {
			LittleFS.remove(tmp);
			return false;
		}
		return true;
	}

private:
	static const char *path() { return "/mtc4pf.mqtt"; }
	struct Record {
		uint16_t version;
		Endpoint endpoint;
		uint32_t check;
	};
	static_assert(sizeof(Record) == 72, "Unexpected MQTT record layout");

	// ASCII hostname or unambiguous dotted decimal IPv4. No URLs, credentials,
	// port suffixes, HTML, octal numbers or truncated numeric addresses.
	static bool validHost(const char *s)
	{
		const size_t n = strnlen(s, sizeof(Endpoint::host));
		if (!n || n >= sizeof(Endpoint::host))
			return false;
		bool numeric = true;
		bool ipv4 = true;
		unsigned parts = 0, value = 0, length = 0;
		for (size_t i = 0; i <= n; ++i) {
			const char c = s[i];
			if (c == '.' || !c) {
				if (!length || s[i - 1] == '-')
					return false;
				if (value > 255 || (length > 1 && s[i - length] == '0') ||
					(!parts && (!value || value >= 224)))
					ipv4 = false;
				++parts;
				length = value = 0;
				continue;
			}
			if (c >= '0' && c <= '9') {
				if (value <= 255)
					value = value * 10 + unsigned(c - '0');
			} else {
				if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
					(c == '-' && length)))
					return false;
				numeric = false;
			}
			++length;
		}
		return !numeric || (ipv4 && parts == 4);
	}

	static uint32_t checksum(const Record &record)
	{
		const uint8_t *bytes = reinterpret_cast<const uint8_t *>(&record);
		uint32_t crc = 0xffffffffU;
		for (size_t i = 0; i < offsetof(Record, check); ++i) {
			crc ^= bytes[i];
			for (unsigned b = 0; b < 8; ++b)
				crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320U : 0U);
		}
		return ~crc;
	}

	static bool read(const char *filename, Endpoint &out)
	{
		File file = LittleFS.open(filename, "r");
		Record record = {};
		if (!file || file.size() != sizeof(record) ||
			file.read(reinterpret_cast<uint8_t *>(&record), sizeof(record)) != sizeof(record) ||
			record.version != 1 || record.check != checksum(record) ||
			!record.endpoint.port || !validHost(record.endpoint.host))
			return false;
		out = record.endpoint;
		return true;
	}
};
