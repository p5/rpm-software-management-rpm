/**
 * \file lib/backend/jsonzstd.cc
 * JSON+ZSTD rpmdb backend - optimized for container layer efficiency
 *
 * This backend stores each package as a separate zstd-compressed JSON file,
 * allowing container layer deduplication when packages are installed/removed.
 */

#include "system.h"

#include <zstd.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/stat.h>
#include <inttypes.h>
#include <errno.h>

#include <string>
#include <vector>
#include <map>
#include <set>
#include <algorithm>
#include <cstring>

#include <rpm/rpmlog.h>
#include <rpm/rpmfileutil.h>
#include <rpm/rpmmacro.h>
#include <rpm/rpmstring.h>
#include <rpm/header.h>
#include "rpmdb_internal.hh"
#include "header_internal.hh"

#include "debug.h"

static const char *MANIFEST_FILE = "manifest.json.zstd";
static const char *DB_SUBDIR = "jsonzstd";
static const int JSON_FORMAT_VERSION = 1;
static const int ZSTD_COMPRESSION_LEVEL = 3;

/* Base64 encoding table */
static const char b64_table[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/* Base64 decoding table */
static const unsigned char b64_decode[256] = {
    255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,
    255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,
    255,255,255,255,255,255,255,255,255,255,255,62, 255,255,255,63,
    52, 53, 54, 55, 56, 57, 58, 59, 60, 61, 255,255,255,  0,255,255,
    255,  0,  1,  2,  3,  4,  5,  6,  7,  8,  9, 10, 11, 12, 13, 14,
    15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 255,255,255,255,255,
    255, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40,
    41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, 255,255,255,255,255,
    255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,
    255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,
    255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,
    255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,
    255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,
    255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,
    255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,
    255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255
};

static std::string base64_encode(const unsigned char *data, size_t len)
{
    std::string result;
    result.reserve(((len + 2) / 3) * 4);

    for (size_t i = 0; i < len; i += 3) {
        unsigned int n = ((unsigned int)data[i]) << 16;
        if (i + 1 < len) n |= ((unsigned int)data[i + 1]) << 8;
        if (i + 2 < len) n |= data[i + 2];

        result.push_back(b64_table[(n >> 18) & 0x3F]);
        result.push_back(b64_table[(n >> 12) & 0x3F]);
        result.push_back((i + 1 < len) ? b64_table[(n >> 6) & 0x3F] : '=');
        result.push_back((i + 2 < len) ? b64_table[n & 0x3F] : '=');
    }
    return result;
}

static std::vector<unsigned char> base64_decode(const std::string &input)
{
    std::vector<unsigned char> result;
    if (input.empty()) return result;

    size_t padding = 0;
    if (input.size() >= 1 && input[input.size() - 1] == '=') padding++;
    if (input.size() >= 2 && input[input.size() - 2] == '=') padding++;

    result.reserve((input.size() / 4) * 3 - padding);

    unsigned int buf = 0;
    int bits = 0;

    for (char c : input) {
        if (c == '=') break;
        unsigned char d = b64_decode[(unsigned char)c];
        if (d == 255) continue;

        buf = (buf << 6) | d;
        bits += 6;

        if (bits >= 8) {
            bits -= 8;
            result.push_back((buf >> bits) & 0xFF);
        }
    }
    return result;
}

/* Simple JSON string unescaping */
static std::string json_unescape(const std::string &s)
{
    std::string result;
    result.reserve(s.size());
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            switch (s[i + 1]) {
                case '"': result += '"'; i++; break;
                case '\\': result += '\\'; i++; break;
                case 'n': result += '\n'; i++; break;
                case 'r': result += '\r'; i++; break;
                case 't': result += '\t'; i++; break;
                default: result += s[i]; break;
            }
        } else {
            result += s[i];
        }
    }
    return result;
}

/* Zstd compression helper */
static std::vector<char> zstd_compress(const char *data, size_t len)
{
    size_t bound = ZSTD_compressBound(len);
    std::vector<char> compressed(bound);
    size_t csize = ZSTD_compress(compressed.data(), bound, data, len,
                                  ZSTD_COMPRESSION_LEVEL);
    if (ZSTD_isError(csize)) {
        rpmlog(RPMLOG_ERR, "zstd compression failed: %s\n",
               ZSTD_getErrorName(csize));
        return {};
    }
    compressed.resize(csize);
    return compressed;
}

/* Zstd decompression helper */
static std::vector<char> zstd_decompress(const char *data, size_t len)
{
    unsigned long long dsize = ZSTD_getFrameContentSize(data, len);
    if (dsize == ZSTD_CONTENTSIZE_ERROR || dsize == ZSTD_CONTENTSIZE_UNKNOWN) {
        /* Try with a reasonable buffer size */
        dsize = len * 10;
    }

    std::vector<char> decompressed(dsize);
    size_t result = ZSTD_decompress(decompressed.data(), dsize, data, len);
    if (ZSTD_isError(result)) {
        rpmlog(RPMLOG_ERR, "zstd decompression failed: %s\n",
               ZSTD_getErrorName(result));
        return {};
    }
    decompressed.resize(result);
    return decompressed;
}

/* Read entire file into vector */
static std::vector<char> read_file(const std::string &path)
{
    std::vector<char> result;
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return result;

    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);

    if (size > 0) {
        result.resize(size);
        if (fread(result.data(), 1, size, f) != (size_t)size) {
            result.clear();
        }
    }
    fclose(f);
    return result;
}

/* Write vector to file atomically */
static bool write_file(const std::string &path, const std::vector<char> &data)
{
    std::string tmppath = path + ".tmp";
    FILE *f = fopen(tmppath.c_str(), "wb");
    if (!f) {
        rpmlog(RPMLOG_ERR, "failed to create %s: %s\n",
               tmppath.c_str(), strerror(errno));
        return false;
    }

    if (fwrite(data.data(), 1, data.size(), f) != data.size()) {
        rpmlog(RPMLOG_ERR, "failed to write %s: %s\n",
               tmppath.c_str(), strerror(errno));
        fclose(f);
        unlink(tmppath.c_str());
        return false;
    }

    if (fclose(f) != 0) {
        unlink(tmppath.c_str());
        return false;
    }

    if (rename(tmppath.c_str(), path.c_str()) != 0) {
        rpmlog(RPMLOG_ERR, "failed to rename %s to %s: %s\n",
               tmppath.c_str(), path.c_str(), strerror(errno));
        unlink(tmppath.c_str());
        return false;
    }

    return true;
}

/* Per-index cursor state */
struct jsonzstd_cursor : public dbiCursor_s {
    rpmTagVal tag;
    int flags;

    /* For iteration */
    std::map<std::string, dbiIndexSet>::iterator idx_iter;
    std::map<std::string, dbiIndexSet>::iterator idx_end;
    std::set<uint32_t>::iterator pkg_iter;
    std::set<uint32_t>::iterator pkg_end;
    std::string current_key;

    /* For pkgdb iteration */
    uint32_t current_hdrNum;
};

/* Database state */
struct jsonzstd_db {
    std::string dbpath;           /* Full path to jsonzstd directory */
    uint32_t nextHdrNum;          /* Next available header number */
    std::set<uint32_t> packages;  /* Set of installed package hdrNums */

    /* Cached header blobs: hdrNum -> blob */
    std::map<uint32_t, std::vector<unsigned char>> pkgCache;

    /* In-memory indexes: tag -> (key -> index set) */
    std::map<rpmDbiTagVal, std::map<std::string, dbiIndexSet>> indexes;

    bool dirty;      /* Manifest needs to be written */
    int opens;       /* Reference count */
    bool readonly;   /* Opened read-only */
};

/* Generate package filename from hdrNum */
static std::string pkg_filename(uint32_t hdrNum)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "%08u.json.zstd", hdrNum);
    return std::string(buf);
}

/* Parse a simple JSON string value after a key */
static std::string parse_json_string(const std::string &json, const std::string &key)
{
    std::string needle = "\"" + key + "\":";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return "";

    pos += needle.size();
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) pos++;

    if (pos >= json.size() || json[pos] != '"') return "";
    pos++;

    size_t start = pos;
    while (pos < json.size() && json[pos] != '"') {
        if (json[pos] == '\\' && pos + 1 < json.size()) pos++;
        pos++;
    }
    return json_unescape(json.substr(start, pos - start));
}

/* Parse a simple JSON integer value after a key */
static uint32_t parse_json_int(const std::string &json, const std::string &key)
{
    std::string needle = "\"" + key + "\":";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return 0;

    pos += needle.size();
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) pos++;

    return (uint32_t)strtoul(json.c_str() + pos, NULL, 10);
}

/* Parse JSON array of integers */
static std::set<uint32_t> parse_json_int_array(const std::string &json, const std::string &key)
{
    std::set<uint32_t> result;
    std::string needle = "\"" + key + "\":";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return result;

    pos += needle.size();
    while (pos < json.size() && json[pos] != '[') pos++;
    if (pos >= json.size()) return result;
    pos++;

    while (pos < json.size() && json[pos] != ']') {
        while (pos < json.size() && (json[pos] == ' ' || json[pos] == ',' ||
               json[pos] == '\t' || json[pos] == '\n')) pos++;
        if (pos >= json.size() || json[pos] == ']') break;

        uint32_t val = (uint32_t)strtoul(json.c_str() + pos, NULL, 10);
        result.insert(val);

        while (pos < json.size() && json[pos] >= '0' && json[pos] <= '9') pos++;
    }
    return result;
}

/* Load manifest file */
static int load_manifest(jsonzstd_db *jdb)
{
    std::string manifest_path = jdb->dbpath + "/" + MANIFEST_FILE;

    std::vector<char> compressed = read_file(manifest_path);
    if (compressed.empty()) {
        /* No manifest - new database */
        jdb->nextHdrNum = 1;
        jdb->packages.clear();
        return 0;
    }

    std::vector<char> json = zstd_decompress(compressed.data(), compressed.size());
    if (json.empty()) {
        rpmlog(RPMLOG_ERR, "failed to decompress manifest\n");
        return -1;
    }

    std::string json_str(json.begin(), json.end());

    uint32_t version = parse_json_int(json_str, "version");
    if (version != JSON_FORMAT_VERSION) {
        rpmlog(RPMLOG_ERR, "unsupported manifest version: %u\n", version);
        return -1;
    }

    jdb->nextHdrNum = parse_json_int(json_str, "nextHdrNum");
    if (jdb->nextHdrNum == 0) jdb->nextHdrNum = 1;

    jdb->packages = parse_json_int_array(json_str, "packages");

    return 0;
}

/* Save manifest file */
static int save_manifest(jsonzstd_db *jdb)
{
    if (!jdb->dirty || jdb->readonly) return 0;

    std::string json = "{\n";
    json += "  \"version\": " + std::to_string(JSON_FORMAT_VERSION) + ",\n";
    json += "  \"nextHdrNum\": " + std::to_string(jdb->nextHdrNum) + ",\n";
    json += "  \"packages\": [";

    bool first = true;
    for (uint32_t hdrNum : jdb->packages) {
        if (!first) json += ", ";
        json += std::to_string(hdrNum);
        first = false;
    }
    json += "]\n}\n";

    std::vector<char> compressed = zstd_compress(json.c_str(), json.size());
    if (compressed.empty()) return -1;

    std::string manifest_path = jdb->dbpath + "/" + MANIFEST_FILE;
    if (!write_file(manifest_path, compressed)) return -1;

    jdb->dirty = false;
    return 0;
}

/* Load a package blob from file */
static std::vector<unsigned char> load_package(jsonzstd_db *jdb, uint32_t hdrNum)
{
    /* Check cache first */
    auto it = jdb->pkgCache.find(hdrNum);
    if (it != jdb->pkgCache.end()) {
        return it->second;
    }

    std::string path = jdb->dbpath + "/" + pkg_filename(hdrNum);
    std::vector<char> compressed = read_file(path);
    if (compressed.empty()) {
        return {};
    }

    std::vector<char> json = zstd_decompress(compressed.data(), compressed.size());
    if (json.empty()) {
        return {};
    }

    std::string json_str(json.begin(), json.end());

    uint32_t version = parse_json_int(json_str, "version");
    if (version != JSON_FORMAT_VERSION) {
        rpmlog(RPMLOG_ERR, "unsupported package version: %u\n", version);
        return {};
    }

    std::string blob_b64 = parse_json_string(json_str, "blob");
    std::vector<unsigned char> blob = base64_decode(blob_b64);

    /* Cache for future access */
    jdb->pkgCache[hdrNum] = blob;

    return blob;
}

/* Save a package blob to file */
static int save_package(jsonzstd_db *jdb, uint32_t hdrNum,
                        const unsigned char *blob, size_t blobLen)
{
    std::string json = "{\n";
    json += "  \"version\": " + std::to_string(JSON_FORMAT_VERSION) + ",\n";
    json += "  \"hdrNum\": " + std::to_string(hdrNum) + ",\n";
    json += "  \"blob\": \"" + base64_encode(blob, blobLen) + "\"\n";
    json += "}\n";

    std::vector<char> compressed = zstd_compress(json.c_str(), json.size());
    if (compressed.empty()) return -1;

    std::string path = jdb->dbpath + "/" + pkg_filename(hdrNum);
    if (!write_file(path, compressed)) return -1;

    /* Update cache */
    jdb->pkgCache[hdrNum] = std::vector<unsigned char>(blob, blob + blobLen);

    return 0;
}

/* Delete a package file */
static int delete_package(jsonzstd_db *jdb, uint32_t hdrNum)
{
    std::string path = jdb->dbpath + "/" + pkg_filename(hdrNum);

    if (unlink(path.c_str()) != 0 && errno != ENOENT) {
        rpmlog(RPMLOG_ERR, "failed to delete %s: %s\n",
               path.c_str(), strerror(errno));
        return -1;
    }

    /* Remove from cache */
    jdb->pkgCache.erase(hdrNum);

    return 0;
}

/* Build in-memory indexes from package headers */
static int rebuild_indexes(jsonzstd_db *jdb, rpmdb rdb)
{
    /* Clear existing indexes */
    for (auto &idx : jdb->indexes) {
        for (auto &entry : idx.second) {
            dbiIndexSetFree(entry.second);
        }
        idx.second.clear();
    }
    jdb->indexes.clear();

    /* Scan all packages and build indexes */
    for (uint32_t hdrNum : jdb->packages) {
        std::vector<unsigned char> blob = load_package(jdb, hdrNum);
        if (blob.empty()) {
            rpmlog(RPMLOG_WARNING, "failed to load package %u for indexing\n", hdrNum);
            continue;
        }

        /* Import header from blob */
        Header h = headerImport(blob.data(), blob.size(), HEADERIMPORT_COPY);
        if (!h) {
            rpmlog(RPMLOG_WARNING, "failed to import header %u\n", hdrNum);
            continue;
        }

        /* Index all configured tags */
        for (int i = 0; i < rdb->db_ndbi; i++) {
            rpmDbiTagVal tag = rdb->db_tags[i];

            struct rpmtd_s tagdata;
            if (headerGet(h, tag, &tagdata, HEADERGET_MINMEM)) {
                const char *str;
                uint32_t idx = 0;

                while ((str = rpmtdNextString(&tagdata)) != NULL) {
                    std::string key(str);

                    dbiIndexSet *setp = &jdb->indexes[tag][key];
                    if (*setp == NULL) {
                        *setp = dbiIndexSetNew(5);
                    }
                    dbiIndexSetAppendOne(*setp, hdrNum, idx, 0);
                    idx++;
                }
                rpmtdFreeData(&tagdata);
            }
        }

        headerFree(h);
    }

    return 0;
}

/* Initialize database */
static int jsonzstd_init(rpmdb rdb, const char *dbhome)
{
    jsonzstd_db *jdb = (jsonzstd_db *)rdb->db_dbenv;

    if (jdb == NULL) {
        jdb = new jsonzstd_db {};
        jdb->dbpath = std::string(dbhome) + "/" + DB_SUBDIR;
        jdb->nextHdrNum = 1;
        jdb->dirty = false;
        jdb->opens = 0;
        jdb->readonly = ((rdb->db_mode & O_ACCMODE) == O_RDONLY);

        /* Create directory if needed */
        struct stat st;
        if (stat(jdb->dbpath.c_str(), &st) != 0) {
            if (!jdb->readonly) {
                if (mkdir(jdb->dbpath.c_str(), 0755) != 0 && errno != EEXIST) {
                    rpmlog(RPMLOG_ERR, "failed to create %s: %s\n",
                           jdb->dbpath.c_str(), strerror(errno));
                    delete jdb;
                    return -1;
                }
            }
        }

        /* Load manifest */
        if (load_manifest(jdb) != 0) {
            delete jdb;
            return -1;
        }

        rdb->db_dbenv = jdb;

        /* Build in-memory indexes */
        if (rebuild_indexes(jdb, rdb) != 0) {
            delete jdb;
            rdb->db_dbenv = NULL;
            return -1;
        }
    }

    jdb->opens++;
    return 0;
}

static int jsonzstd_fini(rpmdb rdb)
{
    jsonzstd_db *jdb = (jsonzstd_db *)rdb->db_dbenv;
    if (!jdb) return 0;

    if (--jdb->opens > 0) return 0;

    /* Save manifest if dirty */
    save_manifest(jdb);

    /* Free indexes */
    for (auto &idx : jdb->indexes) {
        for (auto &entry : idx.second) {
            dbiIndexSetFree(entry.second);
        }
    }

    delete jdb;
    rdb->db_dbenv = NULL;

    return 0;
}

static int jsonzstd_Open(rpmdb rdb, rpmDbiTagVal rpmtag, dbiIndex *dbip, int flags)
{
    int rc = jsonzstd_init(rdb, rpmdbHome(rdb));
    if (rc) return rc;

    dbiIndex dbi = dbiNew(rdb, rpmtag);
    dbi->dbi_db = rdb->db_dbenv;

    if (dbip)
        *dbip = dbi;
    else
        dbiFree(dbi);

    return 0;
}

static int jsonzstd_Close(dbiIndex dbi, unsigned int flags)
{
    jsonzstd_fini(dbi->dbi_rpmdb);
    dbiFree(dbi);
    return 0;
}

static int jsonzstd_Verify(dbiIndex dbi, unsigned int flags)
{
    jsonzstd_db *jdb = (jsonzstd_db *)dbi->dbi_db;
    if (!jdb) return RPMRC_FAIL;

    if (dbi->dbi_type == DBI_SECONDARY)
        return RPMRC_OK;

    int errors = 0;

    /* Verify all packages can be loaded */
    for (uint32_t hdrNum : jdb->packages) {
        std::vector<unsigned char> blob = load_package(jdb, hdrNum);
        if (blob.empty()) {
            rpmlog(RPMLOG_ERR, "verify: failed to load package %u\n", hdrNum);
            errors++;
            continue;
        }

        Header h = headerImport(blob.data(), blob.size(), HEADERIMPORT_COPY);
        if (!h) {
            rpmlog(RPMLOG_ERR, "verify: invalid header for package %u\n", hdrNum);
            errors++;
        } else {
            headerFree(h);
        }
    }

    return (errors == 0) ? RPMRC_OK : RPMRC_FAIL;
}

static void jsonzstd_SetFSync(rpmdb rdb, int enable)
{
    /* No-op: we use atomic rename for writes */
}

static int jsonzstd_Ctrl(rpmdb rdb, dbCtrlOp ctrl)
{
    jsonzstd_db *jdb = (jsonzstd_db *)rdb->db_dbenv;
    if (!jdb) return 0;

    switch (ctrl) {
    case DB_CTRL_UNLOCK_RW:
        /* Sync manifest on unlock */
        save_manifest(jdb);
        break;
    default:
        break;
    }
    return 0;
}

static dbiCursor jsonzstd_CursorInit(dbiIndex dbi, unsigned int flags)
{
    jsonzstd_db *jdb = (jsonzstd_db *)dbi->dbi_db;
    if (!jdb) return NULL;

    jsonzstd_cursor *dbc = new jsonzstd_cursor {};
    dbc->tag = rpmTagGetValue(dbi->dbi_file);
    dbc->flags = flags;
    dbc->current_hdrNum = 0;

    /* Initialize iterators */
    dbc->pkg_iter = jdb->packages.begin();
    dbc->pkg_end = jdb->packages.end();

    auto it = jdb->indexes.find(dbc->tag);
    if (it != jdb->indexes.end()) {
        dbc->idx_iter = it->second.begin();
        dbc->idx_end = it->second.end();
    } else {
        /* Initialize to valid equal iterators to avoid undefined behavior */
        static std::map<std::string, dbiIndexSet> empty_map;
        dbc->idx_iter = empty_map.end();
        dbc->idx_end = empty_map.end();
    }

    return dbc;
}

static dbiCursor jsonzstd_CursorFree(dbiIndex dbi, dbiCursor _dbc)
{
    jsonzstd_cursor *dbc = static_cast<jsonzstd_cursor *>(_dbc);
    if (dbc) {
        delete dbc;
    }
    return NULL;
}

static rpmRC jsonzstd_pkgdbGet(dbiIndex dbi, dbiCursor _dbc, unsigned int hdrNum,
                               unsigned char **hdrBlob, unsigned int *hdrLen)
{
    jsonzstd_db *jdb = (jsonzstd_db *)dbi->dbi_db;
    jsonzstd_cursor *dbc = static_cast<jsonzstd_cursor *>(_dbc);

    if (hdrNum) {
        /* Fetch specific package */
        if (jdb->packages.find(hdrNum) == jdb->packages.end()) {
            return RPMRC_NOTFOUND;
        }

        std::vector<unsigned char> blob = load_package(jdb, hdrNum);
        if (blob.empty()) {
            return RPMRC_FAIL;
        }

        dbc->current_hdrNum = hdrNum;

        if (hdrBlob) {
            *hdrBlob = (unsigned char *)memcpy(xmalloc(blob.size()),
                                                blob.data(), blob.size());
        }
        if (hdrLen) *hdrLen = blob.size();

        return RPMRC_OK;
    } else {
        /* Iterate through all packages */
        if (dbc->pkg_iter == dbc->pkg_end) {
            return RPMRC_NOTFOUND;
        }

        uint32_t num = *dbc->pkg_iter;
        ++dbc->pkg_iter;

        std::vector<unsigned char> blob = load_package(jdb, num);
        if (blob.empty()) {
            return RPMRC_FAIL;
        }

        dbc->current_hdrNum = num;

        if (hdrBlob) {
            *hdrBlob = (unsigned char *)memcpy(xmalloc(blob.size()),
                                                blob.data(), blob.size());
        }
        if (hdrLen) *hdrLen = blob.size();

        return RPMRC_OK;
    }
}

static rpmRC jsonzstd_pkgdbPut(dbiIndex dbi, dbiCursor _dbc, unsigned int *hdrNum,
                               unsigned char *hdrBlob, unsigned int hdrLen)
{
    jsonzstd_db *jdb = (jsonzstd_db *)dbi->dbi_db;

    if (jdb->readonly) {
        return RPMRC_FAIL;
    }

    /* Assign new hdrNum if needed */
    if (*hdrNum == 0) {
        *hdrNum = jdb->nextHdrNum++;
    }

    /* Save package file */
    if (save_package(jdb, *hdrNum, hdrBlob, hdrLen) != 0) {
        return RPMRC_FAIL;
    }

    /* Add to package list */
    jdb->packages.insert(*hdrNum);
    jdb->dirty = true;

    return RPMRC_OK;
}

static rpmRC jsonzstd_pkgdbDel(dbiIndex dbi, dbiCursor _dbc, unsigned int hdrNum)
{
    jsonzstd_db *jdb = (jsonzstd_db *)dbi->dbi_db;

    if (jdb->readonly) {
        return RPMRC_FAIL;
    }

    /* Delete package file */
    if (delete_package(jdb, hdrNum) != 0) {
        return RPMRC_FAIL;
    }

    /* Remove from package list */
    jdb->packages.erase(hdrNum);
    jdb->dirty = true;

    return RPMRC_OK;
}

static unsigned int jsonzstd_pkgdbKey(dbiIndex dbi, dbiCursor _dbc)
{
    jsonzstd_cursor *dbc = static_cast<jsonzstd_cursor *>(_dbc);
    return dbc ? dbc->current_hdrNum : 0;
}

static rpmRC jsonzstd_idxdbGet(dbiIndex dbi, dbiCursor _dbc, const char *keyp,
                               size_t keylen, dbiIndexSet *set, int searchType)
{
    jsonzstd_db *jdb = (jsonzstd_db *)dbi->dbi_db;
    jsonzstd_cursor *dbc = static_cast<jsonzstd_cursor *>(_dbc);
    rpmDbiTagVal tag = rpmTagGetValue(dbi->dbi_file);

    if (keyp) {
        /* Lookup specific key */
        std::string key(keyp, keylen ? keylen : strlen(keyp));

        auto idx_it = jdb->indexes.find(tag);
        if (idx_it == jdb->indexes.end()) {
            return RPMRC_NOTFOUND;
        }

        if (searchType == DBC_PREFIX_SEARCH) {
            /* Prefix search */
            *set = NULL;
            for (auto &entry : idx_it->second) {
                if (entry.first.compare(0, key.size(), key) == 0) {
                    if (*set == NULL) {
                        *set = dbiIndexSetNew(5);
                    }
                    dbiIndexSetAppendSet(*set, entry.second, 0);
                }
            }
            return (*set != NULL) ? RPMRC_OK : RPMRC_NOTFOUND;
        } else {
            /* Exact match */
            auto key_it = idx_it->second.find(key);
            if (key_it == idx_it->second.end()) {
                return RPMRC_NOTFOUND;
            }

            *set = dbiIndexSetNew(dbiIndexSetCount(key_it->second));
            dbiIndexSetAppendSet(*set, key_it->second, 0);
            dbc->current_key = key;
            return RPMRC_OK;
        }
    } else {
        /* Iterate through all keys */
        auto idx_it = jdb->indexes.find(tag);
        if (idx_it == jdb->indexes.end()) {
            return RPMRC_NOTFOUND;
        }

        if (dbc->idx_iter == dbc->idx_end) {
            return RPMRC_NOTFOUND;
        }

        dbc->current_key = dbc->idx_iter->first;

        if (set) {
            *set = dbiIndexSetNew(dbiIndexSetCount(dbc->idx_iter->second));
            dbiIndexSetAppendSet(*set, dbc->idx_iter->second, 0);
        }

        ++dbc->idx_iter;
        return RPMRC_OK;
    }
}

static rpmRC jsonzstd_idxdbPut(dbiIndex dbi, rpmTagVal rpmtag,
                               unsigned int hdrNum, Header h)
{
    jsonzstd_db *jdb = (jsonzstd_db *)dbi->dbi_db;

    if (jdb->readonly) {
        return RPMRC_FAIL;
    }

    struct rpmtd_s tagdata;
    if (!headerGet(h, rpmtag, &tagdata, HEADERGET_MINMEM)) {
        return RPMRC_OK; /* Tag not present, nothing to index */
    }

    const char *str;
    uint32_t idx = 0;

    while ((str = rpmtdNextString(&tagdata)) != NULL) {
        std::string key(str);

        dbiIndexSet *setp = &jdb->indexes[rpmtag][key];
        if (*setp == NULL) {
            *setp = dbiIndexSetNew(5);
        }
        dbiIndexSetAppendOne(*setp, hdrNum, idx, 0);
        idx++;
    }

    rpmtdFreeData(&tagdata);
    return RPMRC_OK;
}

static rpmRC jsonzstd_idxdbDel(dbiIndex dbi, rpmTagVal rpmtag,
                               unsigned int hdrNum, Header h)
{
    jsonzstd_db *jdb = (jsonzstd_db *)dbi->dbi_db;

    if (jdb->readonly) {
        return RPMRC_FAIL;
    }

    auto idx_it = jdb->indexes.find(rpmtag);
    if (idx_it == jdb->indexes.end()) {
        return RPMRC_OK;
    }

    /* Create a set with just this hdrNum for pruning */
    dbiIndexSet delset = dbiIndexSetNew(1);
    dbiIndexSetAppendOne(delset, hdrNum, 0, 0);

    /* Remove hdrNum from all keys in this index */
    std::vector<std::string> empty_keys;
    for (auto &entry : idx_it->second) {
        dbiIndexSetPruneSet(entry.second, delset, 0);
        if (dbiIndexSetCount(entry.second) == 0) {
            empty_keys.push_back(entry.first);
        }
    }

    /* Remove empty keys */
    for (const auto &key : empty_keys) {
        dbiIndexSetFree(idx_it->second[key]);
        idx_it->second.erase(key);
    }

    dbiIndexSetFree(delset);
    return RPMRC_OK;
}

static const void *jsonzstd_idxdbKey(dbiIndex dbi, dbiCursor _dbc, unsigned int *keylen)
{
    jsonzstd_cursor *dbc = static_cast<jsonzstd_cursor *>(_dbc);
    if (!dbc || dbc->current_key.empty()) {
        return NULL;
    }

    if (keylen) {
        *keylen = dbc->current_key.size();
    }
    return dbc->current_key.c_str();
}

struct rpmdbOps_s jsonzstd_dbops = {
    .name       = "jsonzstd",
    .path       = "jsonzstd",

    .open       = jsonzstd_Open,
    .close      = jsonzstd_Close,
    .verify     = jsonzstd_Verify,
    .setFSync   = jsonzstd_SetFSync,
    .ctrl       = jsonzstd_Ctrl,

    .cursorInit = jsonzstd_CursorInit,
    .cursorFree = jsonzstd_CursorFree,

    .pkgdbGet   = jsonzstd_pkgdbGet,
    .pkgdbPut   = jsonzstd_pkgdbPut,
    .pkgdbDel   = jsonzstd_pkgdbDel,
    .pkgdbKey   = jsonzstd_pkgdbKey,

    .idxdbGet   = jsonzstd_idxdbGet,
    .idxdbPut   = jsonzstd_idxdbPut,
    .idxdbDel   = jsonzstd_idxdbDel,
    .idxdbKey   = jsonzstd_idxdbKey
};
