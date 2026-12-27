#pragma once

#include <bearssl/bearssl_hmac.h>
#include <LittleFS.h>
#include <cstring>
#include <stddef.h>

// Version 1: PBKDF2-HMAC-SHA256, one 32-byte block. Store only the
// administrator verifier, separately from the existing Wi-Fi records.
class PortalAdmin {
public:
	struct Record {
		uint32_t version;
		uint8_t salt[16];
		uint8_t digest[32];
		uint32_t check;
	};
	static_assert(sizeof(Record) == 56, "Unexpected admin record layout");

	bool load()
	{
		return read(path, saved);
	}

	static bool valid(const String &password)
	{
		return password.length() >= 12 && password.length() <= 64 &&
			password.length() == strlen(password.c_str());
	}

	// Only in setup mode with the drive locked. On the LAN verification
	// is spread over many controller loop iterations instead.
	void prepare(const String &password, Record &next)
	{
		next = {};
		next.version = 1;
		if (!ESP.random(next.salt, sizeof(next.salt)))
			return;
		start(password, next);
		while (!step())
			yield();
		memcpy(next.digest, sum, sizeof(sum));
		next.check = crc(next);
		clear();
	}

	bool save(const Record &next)
	{
		if (next.version != 1 || crc(next) != next.check)
			return false;
		const char *tmp = "/admin.tmp";
		File f = LittleFS.open(tmp, "w");
		if (!f)
			return false;
		size_t n = f.write(reinterpret_cast<const uint8_t *>(&next), sizeof(next));
		f.close();
		Record verify = {};
		if (n != sizeof(next) || !read(tmp, verify) || memcmp(&verify, &next, n) ||
			!LittleFS.rename(tmp, path))
			return false;
		saved = verify;
		return true;
	}

	void checkPassword(const String &password) { start(password, saved); }

	// Bounded slices: do not hold up the MQTT loop to verify a LAN login.
	bool step()
	{
		const uint32_t since = micros();
		while (remaining) {
			hmac(block, sizeof(block));
			for (size_t i = 0; i < sizeof(sum); ++i)
				sum[i] ^= block[i];
			--remaining;
			if (uint32_t(micros() - since) >= 1800U)
				break;
		}
		return !remaining;
	}

	bool matches()
	{
		volatile uint8_t diff = 0;
		for (size_t i = 0; i < sizeof(sum); ++i)
			diff |= sum[i] ^ saved.digest[i];
		const bool ok = !remaining && saved.version == 1 && diff == 0;
		clear();
		return ok;
	}

	void clear()
	{
		remaining = 0;
		key = {};
		memset(sum, 0, sizeof(sum));
		memset(block, 0, sizeof(block));
	}

private:
	const char *const path = "/mtc4pf.admin";
	Record saved = {};
	br_hmac_key_context key = {};
	uint8_t sum[32] = {};
	uint8_t block[32] = {};
	uint32_t remaining = 0;

	void hmac(const void *input, size_t size)
	{
		br_hmac_context ctx;
		br_hmac_init(&ctx, &key, sizeof(block));
		br_hmac_update(&ctx, input, size);
		br_hmac_out(&ctx, block);
	}

	void start(const String &password, const Record &record)
	{
		br_hmac_key_init(&key, &br_sha256_vtable, password.c_str(), password.length());
		uint8_t first[20] = {};
		memcpy(first, record.salt, sizeof(record.salt));
		first[19] = 1; // PBKDF2 block index, big endian
		hmac(first, sizeof(first));
		memcpy(sum, block, sizeof(block));
		// Part of the version-1 disk format; do not change without migration.
		remaining = 30000U - 1;
	}

	static uint32_t crc(const Record &record)
	{
		const uint8_t *p = reinterpret_cast<const uint8_t *>(&record);
		uint32_t value = 0xffffffffU;
		for (size_t i = 0; i < offsetof(Record, check); ++i) {
			value ^= p[i];
			for (unsigned j = 0; j < 8; ++j)
				value = (value >> 1) ^ ((value & 1) ? 0xedb88320U : 0U);
		}
		return ~value;
	}

	static bool read(const char *file, Record &out)
	{
		File f = LittleFS.open(file, "r");
		return f && f.size() == sizeof(out) &&
			f.read(reinterpret_cast<uint8_t *>(&out), sizeof(out)) == sizeof(out) &&
			out.version == 1 && crc(out) == out.check;
	}
};
