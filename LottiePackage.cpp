#include "LottiePackage.h"

#include <thorvg.h>
#include <cstring>
#include <exception>
#include <map>
#include <set>

#include <zlib.h>

#include "thorvg/src/loaders/lottie/rapidjson/document.h"
#include "thorvg/src/loaders/lottie/rapidjson/stringbuffer.h"
#include "thorvg/src/loaders/lottie/rapidjson/writer.h"

namespace {

typedef std::vector<char> Bytes;
typedef rapidjson::Value Value;

const uint32_t MAX_ENTRY_SIZE = 256 * 1024 * 1024;   // 壊れた zip で巨大な確保をしないための上限

ttstr fromUtf8(const std::string &s)
{
	const tjs_int len = TVPUtf8ToWideCharString(s.c_str(), nullptr);
	if (len <= 0) return ttstr();
	std::vector<tjs_char> buf((size_t)len + 1, 0);
	TVPUtf8ToWideCharString(s.c_str(), buf.data());
	return ttstr(buf.data());
}

void warn(const tjs_char *message, const std::string &name)
{
	TVPAddLog(ttstr(TJS_W("LottiePlayer: ")) + message + fromUtf8(name));
}

bool readStorage(const ttstr &path, Bytes &out)
{
	out.clear();
	iTJSBinaryStream *stream = TVPCreateStream(path, TJS_BS_READ);
	if (!stream) return false;
	const tjs_uint size = (tjs_uint)stream->GetSize();
	out.resize(size);
	const tjs_uint got = size ? stream->Read(out.data(), size) : 0;
	stream->Destruct();
	return size > 0 && got == size;
}

std::string baseName(const std::string &path)
{
	const size_t p = path.find_last_of('/');
	return p == std::string::npos ? path : path.substr(p + 1);
}

// ---- 素材の読み出し元
struct Source
{
	virtual ~Source() {}
	virtual bool read(const std::string &name, bool font, Bytes &out) = 0;
};

// JSON と同じ場所からの相対。 無ければファイル名だけで検索パスから探す
struct StorageSource : Source
{
	ttstr dir;
	explicit StorageSource(const ttstr &path) : dir(TVPExtractStoragePath(path)) {}
	bool read(const std::string &name, bool, Bytes &out) override
	{
		const ttstr full = dir + fromUtf8(name);
		if (TVPIsExistentStorageNoSearch(full)) return readStorage(full, out);
		const ttstr placed = TVPGetPlacedPath(fromUtf8(baseName(name)));
		return !placed.IsEmpty() && readStorage(placed, out);
	}
};

// zip。 dotLottie で使う無圧縮と deflate だけに対応 (暗号化・ZIP64 は不可)
struct ZipSource : Source
{
	struct Entry { std::string name; uint32_t method, crc, packed, size, local; };
	std::map<std::string, Entry> entries;   // キーは小文字にした名前
	const Bytes &data;

	explicit ZipSource(const Bytes &d) : data(d) {}

	uint32_t u16(size_t p) const { return p + 2 <= data.size() ? (uint8_t)data[p] | (uint32_t)(uint8_t)data[p + 1] << 8 : 0; }
	uint32_t u32(size_t p) const { return u16(p) | u16(p + 2) << 16; }

	static std::string lower(std::string s)
	{
		for (char &c : s) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
		return s;
	}

	// 末尾の目次を読む
	bool open()
	{
		if (data.size() < 22) return false;
		size_t end = data.size() - 22;
		for (int n = 0; u32(end) != 0x06054b50; n++) {
			if (n >= 0xffff || end-- == 0) return false;
		}
		size_t p = u32(end + 16);
		for (uint32_t n = u16(end + 10); n > 0; n--) {
			const size_t length = u16(p + 28);
			if (u32(p) != 0x02014b50 || p + 46 + length > data.size()) return false;
			const Entry e = { std::string(data.data() + p + 46, length),
				u16(p + 8) & 1 ? ~0u : u16(p + 10), u32(p + 16), u32(p + 20), u32(p + 24), u32(p + 42) };
			entries[lower(e.name)] = e;
			p += 46 + length + u16(p + 30) + u16(p + 32);
		}
		return true;
	}

	bool entry(const std::string &name, Bytes &out) const
	{
		out.clear();
		const auto it = entries.find(lower(name));
		if (it == entries.end()) return false;
		const Entry &e = it->second;
		if (e.size == 0 || e.size > MAX_ENTRY_SIZE || u32(e.local) != 0x04034b50) return false;
		const size_t start = (size_t)e.local + 30 + u16((size_t)e.local + 26) + u16((size_t)e.local + 28);
		if (start > data.size() || e.packed > data.size() - start) return false;
		const char *src = data.data() + start;
		if (e.method == 0 && e.packed == e.size) {
			out.assign(src, src + e.size);
		} else if (e.method == Z_DEFLATED) {
			out.resize(e.size);
			z_stream z = {};
			if (inflateInit2(&z, -MAX_WBITS) != Z_OK) return out.clear(), false;
			z.next_in = (Bytef *)src;
			z.avail_in = e.packed;
			z.next_out = (Bytef *)out.data();
			z.avail_out = e.size;
			const bool ok = inflate(&z, Z_FINISH) == Z_STREAM_END && z.avail_out == 0;
			inflateEnd(&z);
			if (!ok) out.clear();
		}
		if (!out.empty() && crc32(0, (const Bytef *)out.data(), e.size) == e.crc) return true;
		warn(TJS_W("cannot extract: "), e.name);
		out.clear();
		return false;
	}

	// 参照の書き方は作成ツールでまちまちなので、 決まったフォルダの中もファイル名で探す
	bool read(const std::string &name, bool font, Bytes &out) override
	{
		const std::string base = baseName(name);
		return entry(name, out) ||
			entry((font ? "f/" : "i/") + base, out) ||          // v2
			entry((font ? "fonts/" : "images/") + base, out);   // v1
	}
	// manifest.json が無い・壊れているとき用
	std::vector<std::string> findAnimations() const
	{
		std::vector<std::string> ids;
		for (const auto &item : entries) {
			const std::string &name = item.second.name;
			for (const char *dir : { "a/", "animations/" }) {
				const size_t n = std::strlen(dir);
				if (name.size() > n + 5 && !name.compare(0, n, dir) && !name.compare(name.size() - 5, 5, ".json")) {
					ids.push_back(name.substr(n, name.size() - n - 5));
				}
			}
		}
		return ids;
	}
};

// ---- JSON の部品
const char *getString(const Value &obj, const char *key)
{
	if (!obj.IsObject()) return nullptr;
	const auto it = obj.FindMember(key);
	return it != obj.MemberEnd() && it->value.IsString() ? it->value.GetString() : nullptr;
}

void setMember(Value &obj, const char *key, Value &value, rapidjson::Document::AllocatorType &alloc)
{
	const auto it = obj.FindMember(key);
	if (it != obj.MemberEnd()) it->value = value;
	else obj.AddMember(Value(key, alloc), value, alloc);
}

const char BASE64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string encodeBase64(const Bytes &in)
{
	std::string out;
	out.reserve((in.size() + 2) / 3 * 4);
	for (size_t i = 0; i < in.size(); i += 3) {
		const size_t rest = in.size() - i;
		const uint32_t v = (uint32_t)(uint8_t)in[i] << 16 |
			(rest > 1 ? (uint32_t)(uint8_t)in[i + 1] << 8 : 0) | (rest > 2 ? (uint32_t)(uint8_t)in[i + 2] : 0);
		out += BASE64[v >> 18];
		out += BASE64[v >> 12 & 63];
		out += rest > 1 ? BASE64[v >> 6 & 63] : '=';
		out += rest > 2 ? BASE64[v & 63] : '=';
	}
	return out;
}

Bytes decodeBase64(const char *s)
{
	Bytes out;
	uint32_t v = 0;
	int bits = 0;
	for (; *s && *s != '='; s++) {
		const char *p = std::strchr(BASE64, *s);
		if (!p) continue;
		v = v << 6 | (uint32_t)(p - BASE64);
		if ((bits += 6) >= 8) {
			bits -= 8;
			out.push_back((char)(v >> bits & 0xff));
		}
	}
	return out;
}

bool isExternal(const char *s)
{
	return s && *s && std::strncmp(s, "data:", 5) && !std::strstr(s, "://");
}

// "/images/" のような先頭の / や ./ は、 束の先頭・JSON の場所からの相対とみなす
std::string relative(std::string s)
{
	for (char &c : s) if (c == '\\') c = '/';
	for (;;) {
		if (!s.compare(0, 1, "/")) s.erase(0, 1);
		else if (!s.compare(0, 2, "./")) s.erase(0, 2);
		else return s;
	}
}

const char *imageType(const Bytes &d)
{
	if (d.size() < 12) return nullptr;
	if (!std::memcmp(d.data(), "\x89PNG", 4)) return "png";
	if (!std::memcmp(d.data(), "\xff\xd8\xff", 3)) return "jpeg";
	if (d[0] == '<' || !std::memcmp(d.data(), "\xef\xbb\xbf<", 4)) return "svg+xml";
	return nullptr;
}

// 読めなかった画像の代わり (1x1 の透明 PNG)。 外部参照のまま残すと、
// ThorVG が作業スレッドからファイルを探しに行く
const char EMPTY_IMAGE[] = "data:image/png;base64,"
	"iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAAC0lEQVR4nGNgAAIAAAUAAXpeqz8AAAAASUVORK5CYII=";

bool embedImages(rapidjson::Document &doc, Source &source)
{
	const auto assets = doc.FindMember("assets");
	if (assets == doc.MemberEnd() || !assets->value.IsArray()) return false;
	auto &alloc = doc.GetAllocator();
	bool changed = false;
	for (auto &asset : assets->value.GetArray()) {
		const char *file = getString(asset, "p");
		if (!isExternal(file)) continue;
		const char *dir = getString(asset, "u");
		const std::string name = relative(std::string(dir ? dir : "") + file);
		if (name.find("://") != std::string::npos) continue;

		std::string uri(EMPTY_IMAGE);
		Bytes data;
		if (!source.read(name, false, data)) {
			warn(TJS_W("image not found: "), name);
		} else if (const char *type = imageType(data)) {
			uri = std::string("data:image/") + type + ";base64," + encodeBase64(data);
		} else {
			warn(TJS_W("unsupported image format (use PNG / JPEG / SVG): "), name);
		}
		Value p(uri.c_str(), (rapidjson::SizeType)uri.size(), alloc), u("", alloc), e(1);
		setMember(asset, "p", p, alloc);
		setMember(asset, "u", u, alloc);
		setMember(asset, "e", e, alloc);
		changed = true;
	}
	return changed;
}

// 文字レイヤのフォント名 ("f") の付け替え
void renameFonts(Value &v, const std::map<std::string, std::string> &names, rapidjson::Document::AllocatorType &alloc)
{
	if (v.IsArray()) {
		for (auto &item : v.GetArray()) renameFonts(item, names, alloc);
	} else if (v.IsObject()) {
		// GetObject() は windows.h のマクロと衝突するので使わない
		for (auto m = v.MemberBegin(); m != v.MemberEnd(); ++m) {
			if (m->value.IsString()) {
				if (std::strcmp(m->name.GetString(), "f")) continue;
				const auto it = names.find(m->value.GetString());
				if (it != names.end()) m->value.SetString(it->second.c_str(), alloc);
			} else {
				renameFonts(m->value, names, alloc);
			}
		}
	}
}

// 埋め込み・外部のフォントを ThorVG へ登録し、 JSON は登録名で参照する形にする。
//
// JSON に埋め込んだまま ThorVG へ渡すと、 閉じたあとも解放済みのデータを指す登録が残る。
// また登録名は全体で共有なので、 使う文字だけを抜き出したフォントが同じ名前で
// 複数あると混ざる。 そこで中身から作った名前で登録し、 終了まで残す (同じものは使い回す)。
bool registerFonts(rapidjson::Document &doc, Source &source)
{
	const auto fonts = doc.FindMember("fonts");
	if (fonts == doc.MemberEnd() || !fonts->value.IsObject()) return false;
	const auto list = fonts->value.FindMember("list");
	if (list == fonts->value.MemberEnd() || !list->value.IsArray()) return false;

	static std::set<std::string> registered;
	auto &alloc = doc.GetAllocator();
	std::map<std::string, std::string> names;
	bool changed = false;
	for (auto &font : list->value.GetArray()) {
		const char *path = getString(font, "fPath");
		const char *name = getString(font, "fName");
		if (!path || !*path || !name) continue;
		Bytes data;
		if (isExternal(path)) {
			const std::string file = relative(path);
			if (!source.read(file, true, data)) warn(TJS_W("font not found: "), file);
		} else if (!std::strncmp(path, "data:", 5)) {
			if (const char *body = std::strstr(path, ";base64,")) data = decodeBase64(body + 8);
		} else {
			continue;   // http:// など
		}
		if (!data.empty()) {
			uint64_t hash = 14695981039346656037ull;   // FNV-1a
			for (const char c : data) hash = (hash ^ (uint8_t)c) * 1099511628211ull;
			const std::string unique = "lottie:" + std::to_string(hash) + ":" + std::to_string(data.size());
			if (registered.count(unique) ||
				tvg::Text::load(unique.c_str(), data.data(), (uint32_t)data.size(), "ttf", true) == tvg::Result::Success) {
				registered.insert(unique);
				names[name] = unique;
			} else {
				warn(TJS_W("cannot load the font: "), name);
			}
		}
		font.RemoveMember("fPath");
		changed = true;
	}
	if (names.empty()) return changed;
	for (auto &font : list->value.GetArray()) {
		const char *name = getString(font, "fName");
		const auto it = name ? names.find(name) : names.end();
		if (it != names.end()) font["fName"].SetString(it->second.c_str(), alloc);
	}
	for (const char *key : { "layers", "assets" }) {
		const auto it = doc.FindMember(key);
		if (it != doc.MemberEnd()) renameFonts(it->value, names, alloc);
	}
	return true;
}

void embedAssets(Bytes &json, Source &source)
{
	rapidjson::Document doc;
	doc.Parse<rapidjson::kParseIterativeFlag>(json.data(), json.size());
	if (doc.HasParseError() || !doc.IsObject()) return;   // 良し悪しの判断は ThorVG に任せる
	const bool images = embedImages(doc, source);
	const bool fonts = registerFonts(doc, source);
	if (!images && !fonts) return;
	rapidjson::StringBuffer buf;
	rapidjson::Writer<rapidjson::StringBuffer> writer(buf);
	if (doc.Accept(writer)) json.assign(buf.GetString(), buf.GetString() + buf.GetSize());
}

} // namespace

bool LottiePackage::load(const ttstr &path, const std::string &id)
{
	json.clear();
	animations.clear();
	animation.clear();
	try {
		Bytes data;
		if (!readStorage(path, data)) return false;
		if (data.size() < 4 || std::memcmp(data.data(), "PK\x03\x04", 4)) {
			json.swap(data);
			StorageSource source(path);
			embedAssets(json, source);
			return true;
		}

		ZipSource zip(data);
		if (!zip.open()) {
			TVPAddLog(ttstr(TJS_W("LottiePlayer: cannot open as zip: ")) + path);
			return false;
		}
		Bytes text;
		std::string initial;
		if (zip.entry("manifest.json", text)) {
			rapidjson::Document manifest;
			manifest.Parse<rapidjson::kParseIterativeFlag>(text.data(), text.size());
			if (!manifest.HasParseError() && manifest.IsObject()) {
				const auto list = manifest.FindMember("animations");
				if (list != manifest.MemberEnd() && list->value.IsArray()) {
					for (const auto &item : list->value.GetArray()) {
						if (const char *s = getString(item, "id")) animations.push_back(s);
					}
				}
				const auto init = manifest.FindMember("initial");                         // v2
				const char *s = init != manifest.MemberEnd() ? getString(init->value, "animation") : nullptr;
				if (!s) s = getString(manifest, "activeAnimationId");                     // v1
				if (s) initial = s;
			}
		}
		if (animations.empty()) animations = zip.findAnimations();

		const auto pick = [&](const std::string &name) {
			if (name.empty() || !(zip.entry("a/" + name + ".json", json) || zip.entry("animations/" + name + ".json", json))) return false;
			animation = name;
			return true;
		};
		if (!id.empty()) {
			if (!pick(id)) {
				warn(TJS_W("animation not found: "), id);
				return false;
			}
		} else if (!pick(initial) && (animations.empty() || !pick(animations[0]))) {
			TVPAddLog(ttstr(TJS_W("LottiePlayer: no animation in the file: ")) + path);
			return false;
		}
		embedAssets(json, zip);
		return true;
	} catch (const std::exception &) {   // メモリ不足など
		json.clear();
		return false;
	}
}
