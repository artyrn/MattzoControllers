#pragma once

#include <LittleFS.h>
#include <cstring>
#include <ctype.h>
#include <stddef.h>

// No EEPROM writes: the controller ID remains owned by the shared library.
// Credentials are local plaintext, not a backup/export or part of the web page.
class PortalWifiStore {
public:
	struct Credentials {
		char ssid[33];
		char key[65];
	};

	static bool valid(const Credentials &value)
	{
		const size_t n = strnlen(value.ssid, sizeof(value.ssid));
		const size_t k = strnlen(value.key, sizeof(value.key));
		if (!n || n > 32 || k < 8 || k > 64)
			return false;
		for (size_t i = 0; i < n; ++i)
			if (uint8_t(value.ssid[i]) < 32 || uint8_t(value.ssid[i]) == 127)
				return false;
		for (size_t i = 0; i < k; ++i) {
			const uint8_t c = value.key[i];
			if (c < 32 || c == 127 || (k == 64 && !isxdigit(c)))
				return false;
		}
		return true;
	}

	// A candidate survives reboot, but never overwrites the working file
	// until a station connection with an IP address has been observed.
	bool load(Credentials &out)
	{
		LittleFSConfig config;
		config.setAutoFormat(false);
		Serial.printf("LFS: flash=%lu fs_start=0x%08lx fs_size=%lu\n",
			(unsigned long)ESP.getFlashChipRealSize(), (unsigned long)FS_PHYS_ADDR,
			(unsigned long)FS_PHYS_SIZE);
		configured = LittleFS.setConfig(config);
		mounted = configured && LittleFS.begin();
		if (!mounted) {
			Serial.println(configured ? F("LFS: mount failed; checking partition (read only)")
				: F("LFS: setConfig failed; no format allowed"));
			// USB diagnostics at boot, before the AP starts. Never print contents.
			erasedPartition();
			return false;
		}
		reportUsage();
		trial = read(candidate, out);
		if (trial)
			return true;
		return read(current, out);
	}

	bool ready() const { return mounted; }
	bool testing() const { return trial; }
	bool canRestore() const
	{
		Credentials previous = {};
		return trial && read(current, previous);
	}

	bool restore()
	{
		if (!canRestore() || !LittleFS.remove(candidate))
			return failure(F("LFS: restore failed"));
		return true;
	}

	bool stage(const Credentials &next)
	{
		Serial.println(F("LFS: save requested"));
		if (!valid(next))
			return failure(F("LFS: invalid record"));
		// A new board has no filesystem image. Never format an unrecognised
		// or damaged non-empty partition, even on explicit Save.
		if (!mounted) {
			// Recheck at the time of the explicit save, not only at boot.
			if (!configured)
				return failure(F("LFS: unsafe config; no format"));
			if (!erasedPartition())
				return failure(F("LFS: format refused"));
			if (!LittleFS.format())
				return failure(F("LFS: format failed"));
			if (!LittleFS.begin())
				return failure(F("LFS: mount after format failed"));
			mounted = true;
			reportUsage();
		}
		Record data = {};
		data.version = 1;
		data.wifi = next;
		data.check = checksum(data);
		File file = LittleFS.open(temp, "w");
		if (!file)
			return failure(F("LFS: cannot open temporary file for writing"));
		const size_t written = file.write(reinterpret_cast<const uint8_t *>(&data), sizeof(data));
		file.close();
		Credentials verify = {};
		if (written != sizeof(data))
			return failure(F("LFS: short write"));
		if (!read(temp, verify))
			return failure(F("LFS: reopen, length or checksum failed"));
		if (memcmp(&verify, &next, sizeof(next)) != 0)
			return failure(F("LFS: read-back mismatch"));
		if (!LittleFS.rename(temp, candidate))
			return failure(F("LFS: rename temporary to candidate failed"));
		Serial.println(F("LFS: candidate saved"));
		return true;
	}

	bool accept(const Credentials &connected)
	{
		if (!trial)
			return true;
		Credentials check = {};
		if (!read(candidate, check) || memcmp(&check, &connected, sizeof(check)) != 0)
			return failure(F("LFS: candidate verification failed"));
		if (!LittleFS.rename(candidate, current))
			return failure(F("LFS: candidate promotion failed"));
		trial = false;
		return true;
	}

private:
	const char *const current = "/mtc4pf.wifi";
	const char *const candidate = "/mtc4pf.try";
	const char *const temp = "/mtc4pf.tmp";
	bool configured = false;
	bool mounted = false;
	bool trial = false;

	struct Record {
		uint16_t version;
		Credentials wifi;
		uint32_t check;
	};
	static_assert(sizeof(Record) == 104, "Unexpected WiFi record padding");

	static uint32_t checksum(const Record &data)
	{
		const uint8_t *p = reinterpret_cast<const uint8_t *>(&data);
		uint32_t crc = 0xffffffffU;
		for (size_t i = 0; i < offsetof(Record, check); ++i) {
			crc ^= p[i];
			for (int b = 0; b < 8; ++b)
				crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320U : 0U);
		}
		return ~crc;
	}

	static bool read(const char *path, Credentials &out)
	{
		File file = LittleFS.open(path, "r");
		Record data = {};
		if (!file || file.size() != sizeof(data) ||
			file.read(reinterpret_cast<uint8_t *>(&data), sizeof(data)) != sizeof(data) ||
			data.version != 1 || data.check != checksum(data) || !valid(data.wifi))
			return false;
		out = data.wifi;
		return true;
	}

	static bool failure(const __FlashStringHelper *message)
	{
		Serial.println(message);
		return false;
	}

	static void reportUsage()
	{
		FSInfo usage = {};
		if (LittleFS.info(usage)) {
			Serial.printf("LFS: mounted total=%lu used=%lu block=%lu\n",
				(unsigned long)usage.totalBytes, (unsigned long)usage.usedBytes,
				(unsigned long)usage.blockSize);
		} else {
			Serial.println(F("LFS: mounted; info unavailable"));
		}
	}

	static bool erasedPartition()
	{
		// Use the same linker-defined boundaries as ESP8266 LittleFS.
		uint32_t buf[64];
		const uint32_t size = FS_PHYS_SIZE;
		const uint32_t flash = ESP.getFlashChipRealSize();
		if (!size || size % sizeof(buf) || FS_PHYS_ADDR > flash || size > flash - FS_PHYS_ADDR)
			return failure(F("LFS: invalid partition bounds"));
		for (uint32_t offset = 0; offset < size; offset += sizeof(buf)) {
			const uint32_t addr = FS_PHYS_ADDR + offset;
			if (!ESP.flashRead(addr, buf, sizeof(buf))) {
				Serial.printf("LFS: flash read failed at 0x%08lx\n", (unsigned long)addr);
				return false;
			}
			for (size_t i = 0; i < sizeof(buf) / sizeof(buf[0]); ++i) {
				if (buf[i] == 0xffffffffU)
					continue;
				Serial.printf("LFS: non-empty partition at 0x%08lx; no format\n",
					(unsigned long)(addr + i * sizeof(buf[0])));
				return false;
			}
			if ((offset & 4095U) == 0)
				yield();
		}
		Serial.println(F("LFS: partition fully erased"));
		return true;
	}
};
