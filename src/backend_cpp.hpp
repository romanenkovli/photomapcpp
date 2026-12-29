#pragma once
#include <wx/wx.h>
#include <wx/image.h>
#include <sqlite3.h>
#include <libexif/exif-data.h>
#include <webp/encode.h>
#include <webp/decode.h>
#include <ogrsf_frmts.h>
#include <cpl_json.h>
#include <curl/curl.h>
#include "../third_party/pmtiles.hpp"
#ifdef HAVE_LIBHEIF
#include <libheif/heif.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#ifndef _WIN32
#include <sys/wait.h>
#endif

namespace fs = std::filesystem;

// Перевод std::string (UTF-8) <-> fs::path независимо от платформенной кодировки.
inline fs::path u8_to_path(const std::string& s) {
#ifdef __cpp_char8_t
    return fs::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
#else
    return fs::path(s);
#endif
}
inline std::string path_to_u8(const fs::path& p) { return p.u8string(); }

// Запуск внешней команды. На Windows командная строка оборачивается во внешние
// кавычки, чтобы cmd.exe корректно обрабатывал пути с пробелами и несколько
// аргументов в кавычках (pmtiles.exe, gdalbuildvrt, gdalwarp, gdal_contour,
// ogr2ogr, tippecanoe).
static int run_shell_cmd(const std::string& cmd) {
#ifdef _WIN32
    return std::system(("\"" + cmd + "\"").c_str());
#else
    return std::system(cmd.c_str());
#endif
}

struct PhotoItem {
    int id = 0;
    std::string original_path;
    std::string name;
    int year = 0;
    double lat = 0.0;
    double lon = 0.0;
    bool has_loc = false;
    std::string preview_rel;
    int rotation = 0;
    std::string tags;
};

struct DownloadedRegion {
    std::string code;
    std::string name;
    uintmax_t size_bytes = 0;
    uintmax_t contours_size_bytes = 0;
    int max_zoom = 14;
};

struct RegionLookup {
    bool found = false;
    bool downloaded = false;
    bool contours_downloaded = false;
    std::string code;
    std::string name;
    std::string level;
    int max_zoom = 0;
};

struct ProgressState {
    bool active = false;
    int percent = 0;
    std::string stage;
};

inline wxImage load_webp_image(const fs::path& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return wxImage();
    std::string buf((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    int w = 0, h = 0;
    uint8_t* rgb = WebPDecodeRGB(reinterpret_cast<const uint8_t*>(buf.data()), buf.size(), &w, &h);
    if (!rgb || w <= 0 || h <= 0) {
        if (rgb) WebPFree(rgb);
        return wxImage();
    }
    wxImage img(w, h);
    std::memcpy(img.GetData(), rgb, size_t(w) * h * 3);
    WebPFree(rgb);
    return img;
}

inline bool save_webp_preview(const fs::path& src, const fs::path& dst, int rotation_deg = 0) {
    wxImage img;
    std::string ext = src.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return char(std::tolower(c)); });
#ifdef HAVE_LIBHEIF
    if (ext == ".heic" || ext == ".heif") {
        struct heif_context* ctx = heif_context_alloc();
        if (!ctx) return false;
        bool ok = false;
        if (heif_context_read_from_file(ctx, path_to_u8(src).c_str(), nullptr) .code == heif_error_Ok) {
            struct heif_image_handle* handle = nullptr;
            if (heif_context_get_primary_image_handle(ctx, &handle) .code == heif_error_Ok && handle) {
                struct heif_image* himg = nullptr;
                if (heif_decode_image(handle, &himg, heif_colorspace_RGB,
                                      heif_chroma_interleaved_RGB, nullptr) .code == heif_error_Ok && himg) {
                    int w = heif_image_get_width(himg, heif_channel_interleaved);
                    int h = heif_image_get_height(himg, heif_channel_interleaved);
                    int stride = 0;
                    const uint8_t* data = heif_image_get_plane_readonly(himg, heif_channel_interleaved, &stride);
                    if (data && w > 0 && h > 0) {
                        img.Create(w, h);
                        uint8_t* out = img.GetData();
                        for (int y = 0; y < h; ++y)
                            std::memcpy(out + size_t(y) * w * 3, data + size_t(y) * stride, size_t(w) * 3);
                        ok = true;
                    }
                    heif_image_release(himg);
                }
                heif_image_handle_release(handle);
            }
        }
        heif_context_free(ctx);
        if (!ok) return false;
    }
#endif
    if (!img.IsOk()) {
        wxLogNull no_log;
        if (!img.LoadFile(wxString::FromUTF8(path_to_u8(src)))) return false;
    }
    int rot = ((rotation_deg % 360) + 360) % 360;
    if (rot == 90) img = img.Rotate90(true);
    else if (rot == 180) img = img.Rotate180();
    else if (rot == 270) img = img.Rotate90(false);

    int w = img.GetWidth(), h = img.GetHeight();
    if (w <= 0 || h <= 0) return false;
    if (w > 320 || h > 320) {
        if (w >= h) { h = std::max(1, int(std::lround(double(h) * 320.0 / w))); w = 320; }
        else { w = std::max(1, int(std::lround(double(w) * 320.0 / h))); h = 320; }
        img = img.Scale(w, h, wxIMAGE_QUALITY_BILINEAR);
    }
    uint8_t* out_buf = nullptr;
    size_t sz = WebPEncodeRGB(img.GetData(), w, h, w * 3, 82.0f, &out_buf);
    if (!out_buf || sz == 0) return false;
    fs::create_directories(dst.parent_path());
    std::ofstream out(dst, std::ios::binary);
    out.write(reinterpret_cast<const char*>(out_buf), static_cast<std::streamsize>(sz));
    WebPFree(out_buf);
    return bool(out);
}

inline double exif_rational_to_double(ExifRational r) {
    return r.denominator ? double(r.numerator) / double(r.denominator) : 0.0;
}

inline void read_exif_meta(const fs::path& fp, int& out_year, bool& out_has_gps, double& out_lat, double& out_lon, int& out_orient_deg) {
    out_year = 0; out_has_gps = false; out_lat = 0.0; out_lon = 0.0; out_orient_deg = 0;
    ExifData* ed = nullptr;
#ifdef HAVE_LIBHEIF
    std::string ext_l = fp.extension().string();
    std::transform(ext_l.begin(), ext_l.end(), ext_l.begin(),
                   [](unsigned char c) { return char(std::tolower(c)); });
    if (ext_l == ".heic" || ext_l == ".heif") {
        struct heif_context* ctx = heif_context_alloc();
        if (ctx && heif_context_read_from_file(ctx, path_to_u8(fp).c_str(), nullptr) .code == heif_error_Ok) {
            struct heif_image_handle* handle = nullptr;
            if (heif_context_get_primary_image_handle(ctx, &handle) .code == heif_error_Ok && handle) {
                int n = heif_image_handle_get_number_of_metadata_blocks(handle, "Exif");
                if (n > 0) {
                    std::vector<heif_item_id> ids;
                    ids.resize(size_t(n));
                    n = heif_image_handle_get_list_of_metadata_block_IDs(handle, "Exif", ids.data(), n);
                    if (n > 0) {
                        size_t sz = heif_image_handle_get_metadata_size(handle, ids[0]);
                        if (sz > 4) {
                            std::vector<uint8_t> meta(sz);
                            if (heif_image_handle_get_metadata(handle, ids[0], meta.data()).code == heif_error_Ok) {
                                const uint8_t* p = meta.data();
                                size_t off = 0;
                                if (!(p[4] == 'E' && p[5] == 'x' && p[6] == 'i' && p[7] == 'f')) off = 4;
                                if (sz - off >= 6 && p[off] == 'E' && p[off+1] == 'x' && p[off+2] == 'i' && p[off+3] == 'f') off += 6;
                                if (off < sz)
                                    ed = exif_data_new_from_data(p + off, sz - off);
                            }
                        }
                    }
                }
                heif_image_handle_release(handle);
            }
        }
        if (ctx) heif_context_free(ctx);
    }
#endif
    if (!ed) ed = exif_data_new_from_file(path_to_u8(fp).c_str());
    if (ed) {
    ExifByteOrder order = exif_data_get_byte_order(ed);

    auto get_str = [&](ExifIfd ifd, ExifTag tag) -> std::string {
        ExifEntry* e = exif_content_get_entry(ed->ifd[ifd], tag);
        if (!e) return {};
        char buf[128];
        exif_entry_get_value(e, buf, sizeof(buf));
        return std::string(buf);
    };

    std::string dt = get_str(EXIF_IFD_EXIF, EXIF_TAG_DATE_TIME_ORIGINAL);
    if (dt.empty()) dt = get_str(EXIF_IFD_0, EXIF_TAG_DATE_TIME);
    if (dt.size() >= 4) {
        int y = std::atoi(dt.substr(0, 4).c_str());
        if (y >= 1950 && y <= 2100) out_year = y;
    }

    ExifEntry* oe = exif_content_get_entry(ed->ifd[EXIF_IFD_0], EXIF_TAG_ORIENTATION);
    if (oe && oe->format == EXIF_FORMAT_SHORT && oe->components >= 1) {
        uint16_t ori = exif_get_short(oe->data, order);
        if (ori == 6) out_orient_deg = 90;
        else if (ori == 3) out_orient_deg = 180;
        else if (ori == 8) out_orient_deg = 270;
    }

    auto read_dms = [&](ExifTag tag, double& deg) -> bool {
        ExifEntry* e = exif_content_get_entry(ed->ifd[EXIF_IFD_GPS], tag);
        if (!e || e->format != EXIF_FORMAT_RATIONAL || e->components < 3) return false;
        double d = exif_rational_to_double(exif_get_rational(e->data, order));
        double m = exif_rational_to_double(exif_get_rational(e->data + 8, order));
        double s = exif_rational_to_double(exif_get_rational(e->data + 16, order));
        deg = d + m / 60.0 + s / 3600.0;
        return true;
    };

    double lat = 0.0, lon = 0.0;
    if (read_dms(ExifTag(EXIF_TAG_GPS_LATITUDE), lat) && read_dms(ExifTag(EXIF_TAG_GPS_LONGITUDE), lon)) {
        std::string lat_ref = get_str(EXIF_IFD_GPS, ExifTag(EXIF_TAG_GPS_LATITUDE_REF));
        std::string lon_ref = get_str(EXIF_IFD_GPS, ExifTag(EXIF_TAG_GPS_LONGITUDE_REF));
        if (!lat_ref.empty() && (lat_ref[0] == 'S' || lat_ref[0] == 's')) lat = -lat;
        if (!lon_ref.empty() && (lon_ref[0] == 'W' || lon_ref[0] == 'w')) lon = -lon;
        if (std::fabs(lat) > 1e-6 || std::fabs(lon) > 1e-6) {
            out_has_gps = true; out_lat = lat; out_lon = lon;
        }
    }
    exif_data_free(ed);
    }
    if (out_year == 0) {
        std::string fn = fp.filename().string();
        for (size_t i = 0; i + 4 <= fn.size(); ++i) {
            if (std::isdigit(static_cast<unsigned char>(fn[i])) &&
                std::isdigit(static_cast<unsigned char>(fn[i+1])) &&
                std::isdigit(static_cast<unsigned char>(fn[i+2])) &&
                std::isdigit(static_cast<unsigned char>(fn[i+3]))) {
                int y = std::atoi(fn.substr(i, 4).c_str());
                if (y >= 1950 && y <= 2100) { out_year = y; break; }
            }
        }
    }
    if (out_year == 0) {
        std::error_code ec;
        auto ft = fs::last_write_time(fp, ec);
        if (!ec) {
            auto sctp = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
                ft - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
            std::time_t tt = std::chrono::system_clock::to_time_t(sctp);
            if (std::tm* tm = std::localtime(&tt)) {
                int y = tm->tm_year + 1900;
                if (y >= 1950 && y <= 2100) out_year = y;
            }
        }
    }
}

class LocalBackend {
    fs::path root_dir;
    fs::path data_dir;
    fs::path db_path;
    fs::path regions_dir;
    fs::path contours_dir;
    fs::path previews_dir;
    fs::path dem_cache_dir;
    fs::path world_pmtiles;
    fs::path gpkg_path;
    fs::path geojson_dir;
    fs::path pmtiles_bin;

    std::mutex db_mtx;
    sqlite3* db = nullptr;

    std::mutex pm_mtx;
    std::unordered_map<std::string, std::unique_ptr<pmtiles::Archive>> archives;

    std::mutex prog_mtx;
    ProgressState prog;

    pmtiles::Archive* get_archive(const fs::path& p) {
        if (!fs::exists(p)) return nullptr;
        std::string key = p.string();
        auto it = archives.find(key);
        if (it != archives.end() && it->second && it->second->is_open()) return it->second.get();
        auto arc = std::make_unique<pmtiles::Archive>();
        if (!arc->open(key)) return nullptr;
        auto* ptr = arc.get();
        archives[key] = std::move(arc);
        return ptr;
    }

    void exec_sql(const char* sql) {
        char* err = nullptr;
        sqlite3_exec(db, sql, nullptr, nullptr, &err);
        if (err) sqlite3_free(err);
    }

public:
    LocalBackend(const fs::path& app_root) : root_dir(app_root) {
        data_dir = root_dir / "data";
        db_path = data_dir / "archive.sqlite";
        regions_dir = data_dir / "maps" / "regions";
        contours_dir = data_dir / "maps" / "contours";
        previews_dir = data_dir / "previews";
        dem_cache_dir = data_dir / "dem_cache";
        world_pmtiles = data_dir / "maps" / "world_overview.pmtiles";
        gpkg_path = data_dir / "regions_index.gpkg";
        geojson_dir = data_dir / "regions_geojson";
#ifdef _WIN32
        pmtiles_bin = root_dir / "tools" / "pmtiles.exe";
#else
        pmtiles_bin = root_dir / "tools" / "pmtiles";
#endif
        fs::create_directories(regions_dir);
        fs::create_directories(contours_dir);
        fs::create_directories(previews_dir);
        fs::create_directories(dem_cache_dir);

        GDALAllRegister();
        sqlite3_open(db_path.string().c_str(), &db);
        exec_sql("CREATE TABLE IF NOT EXISTS photos ("
                 "id INTEGER PRIMARY KEY AUTOINCREMENT, "
                 "original_path TEXT UNIQUE NOT NULL, "
                 "year INTEGER, lat REAL, lon REAL, preview_rel TEXT, rotation INTEGER DEFAULT 0);");
        exec_sql("ALTER TABLE photos ADD COLUMN rotation INTEGER DEFAULT 0;");
        exec_sql("ALTER TABLE photos ADD COLUMN tags TEXT DEFAULT '';");
        exec_sql("CREATE TABLE IF NOT EXISTS downloaded_regions ("
                 "code TEXT PRIMARY KEY, name TEXT, level TEXT, downloaded_at TEXT);");
    }

    ~LocalBackend() {
        if (db) sqlite3_close(db);
    }

    fs::path data_root() const { return data_dir; }

    void set_progress(const std::string& stage, int pct, bool active) {
        std::lock_guard<std::mutex> lk(prog_mtx);
        prog.stage = stage; prog.percent = pct; prog.active = active;
    }
    ProgressState get_progress() {
        std::lock_guard<std::mutex> lk(prog_mtx);
        return prog;
    }

    void reload_archives() {
        std::lock_guard<std::mutex> lk(pm_mtx);
        archives.clear();
    }

    std::string get_base_tile(int z, int x, int y) {
        std::lock_guard<std::mutex> lk(pm_mtx);
        if (z <= 5) {
            auto* w = get_archive(world_pmtiles);
            return w ? w->get_tile(uint8_t(z), uint32_t(x), uint32_t(y)) : std::string{};
        }
        std::string best;
        if (fs::exists(regions_dir)) {
            for (const auto& entry : fs::directory_iterator(regions_dir)) {
                if (entry.path().extension() != ".pmtiles") continue;
                auto* arc = get_archive(entry.path());
                if (!arc) continue;
                std::string d = arc->get_tile(uint8_t(z), uint32_t(x), uint32_t(y));
                if (!d.empty() && d.size() > best.size()) best = std::move(d);
            }
        }
        if (!best.empty()) return best;
        auto* w = get_archive(world_pmtiles);
        return w ? w->get_tile(uint8_t(z), uint32_t(x), uint32_t(y)) : std::string{};
    }

    std::string get_contour_tile(int z, int x, int y) {
        std::lock_guard<std::mutex> lk(pm_mtx);
        std::string best;
        if (fs::exists(contours_dir)) {
            for (const auto& entry : fs::directory_iterator(contours_dir)) {
                if (entry.path().extension() != ".pmtiles") continue;
                auto* arc = get_archive(entry.path());
                if (!arc) continue;
                std::string d = arc->get_tile(uint8_t(z), uint32_t(x), uint32_t(y));
                if (!d.empty() && d.size() > best.size()) best = std::move(d);
            }
        }
        return best;
    }

    std::vector<PhotoItem> list_photos(bool only_unplaced, const std::string& folder_filter) {
        std::lock_guard<std::mutex> lk(db_mtx);
        std::vector<PhotoItem> out;
        std::string sql = "SELECT id, original_path, COALESCE(year, 0), lat, lon, COALESCE(preview_rel, ''), COALESCE(rotation, 0), COALESCE(tags, '') FROM photos ";
        if (only_unplaced) sql += "WHERE lat IS NULL OR lon IS NULL ";
        sql += "ORDER BY id DESC;";
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return out;

        std::string pref;
        if (!folder_filter.empty()) {
            std::error_code ec;
            fs::path fp = fs::weakly_canonical(u8_to_path(folder_filter), ec);
            pref = path_to_u8(ec ? u8_to_path(folder_filter) : fp);
            if (!pref.empty() && pref.back() != '/' && pref.back() != '\\') pref += fs::path::preferred_separator;
        }

        while (sqlite3_step(st) == SQLITE_ROW) {
            PhotoItem p;
            p.id = sqlite3_column_int(st, 0);
            const char* op = reinterpret_cast<const char*>(sqlite3_column_text(st, 1));
            p.original_path = op ? op : "";
            if (!pref.empty() && p.original_path.compare(0, pref.size(), pref) != 0) continue;
            p.name = path_to_u8(fs::path(p.original_path).filename());
            p.year = sqlite3_column_int(st, 2);
            if (sqlite3_column_type(st, 3) != SQLITE_NULL && sqlite3_column_type(st, 4) != SQLITE_NULL) {
                p.has_loc = true;
                p.lat = sqlite3_column_double(st, 3);
                p.lon = sqlite3_column_double(st, 4);
            }
            const char* pr = reinterpret_cast<const char*>(sqlite3_column_text(st, 5));
            p.preview_rel = pr ? pr : "";
            p.rotation = sqlite3_column_int(st, 6);
            const char* tg = reinterpret_cast<const char*>(sqlite3_column_text(st, 7));
            p.tags = tg ? tg : "";
            out.push_back(std::move(p));
        }
        sqlite3_finalize(st);
        return out;
    }

    void set_photo_location(int pid, double lat, double lon) {
        std::lock_guard<std::mutex> lk(db_mtx);
        sqlite3_stmt* st = nullptr;
        sqlite3_prepare_v2(db, "UPDATE photos SET lat = ?, lon = ? WHERE id = ?;", -1, &st, nullptr);
        sqlite3_bind_double(st, 1, lat);
        sqlite3_bind_double(st, 2, lon);
        sqlite3_bind_int(st, 3, pid);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }

    static std::string normalize_tags(const std::string& raw_tags) {
        std::vector<std::string> parts;
        std::string cur;
        for (char c : raw_tags) {
            if (c == ',' || c == '\n' || c == ';') {
                while (!cur.empty() && (cur.back() == ' ' || cur.back() == '\t')) cur.pop_back();
                if (!cur.empty()) parts.push_back(cur);
                cur.clear();
            } else if (c != '\r') {
                if (cur.empty() && (c == ' ' || c == '\t')) continue;
                cur += (char)std::tolower((unsigned char)c);
            }
        }
        while (!cur.empty() && (cur.back() == ' ' || cur.back() == '\t')) cur.pop_back();
        if (!cur.empty()) parts.push_back(cur);
        std::string norm;
        std::vector<std::string> seen;
        for (const auto& t : parts) {
            if (std::find(seen.begin(), seen.end(), t) != seen.end()) continue;
            seen.push_back(t);
            if (!norm.empty()) norm += ",";
            norm += t;
        }
        return norm;
    }

    std::string get_photo_tags(int pid) {
        std::lock_guard<std::mutex> lk(db_mtx);
        sqlite3_stmt* st = nullptr;
        std::string tags;
        if (sqlite3_prepare_v2(db, "SELECT COALESCE(tags, '') FROM photos WHERE id = ?;", -1, &st, nullptr) == SQLITE_OK) {
            sqlite3_bind_int(st, 1, pid);
            if (sqlite3_step(st) == SQLITE_ROW) {
                const char* tg = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
                if (tg) tags = tg;
            }
        }
        sqlite3_finalize(st);
        return tags;
    }

    std::string add_photo_tags(int pid, const std::string& raw_tags) {
        std::string combined = get_photo_tags(pid);
        if (!combined.empty()) combined += ",";
        combined += raw_tags;
        std::string norm = normalize_tags(combined);
        std::lock_guard<std::mutex> lk(db_mtx);
        sqlite3_stmt* st = nullptr;
        sqlite3_prepare_v2(db, "UPDATE photos SET tags = ? WHERE id = ?;", -1, &st, nullptr);
        sqlite3_bind_text(st, 1, norm.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st, 2, pid);
        sqlite3_step(st);
        sqlite3_finalize(st);
        return norm;
    }

    std::string set_photo_tags(int pid, const std::string& raw_tags) {
        std::string norm = normalize_tags(raw_tags);
        std::lock_guard<std::mutex> lk(db_mtx);
        sqlite3_stmt* st = nullptr;
        sqlite3_prepare_v2(db, "UPDATE photos SET tags = ? WHERE id = ?;", -1, &st, nullptr);
        sqlite3_bind_text(st, 1, norm.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st, 2, pid);
        sqlite3_step(st);
        sqlite3_finalize(st);
        return norm;
    }

    void clear_photo_location(int pid) {
        std::lock_guard<std::mutex> lk(db_mtx);
        sqlite3_stmt* st = nullptr;
        sqlite3_prepare_v2(db, "UPDATE photos SET lat = NULL, lon = NULL WHERE id = ?;", -1, &st, nullptr);
        sqlite3_bind_int(st, 1, pid);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }

    void set_photo_year(int pid, int year) {
        std::lock_guard<std::mutex> lk(db_mtx);
        sqlite3_stmt* st = nullptr;
        sqlite3_prepare_v2(db, "UPDATE photos SET year = ? WHERE id = ?;", -1, &st, nullptr);
        sqlite3_bind_int(st, 1, year);
        sqlite3_bind_int(st, 2, pid);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }

    void rotate_photo(int pid, int delta_deg) {
        std::string orig, prev_rel;
        int new_rot = 0, orient_deg = 0;
        {
            std::lock_guard<std::mutex> lk(db_mtx);
            sqlite3_stmt* st = nullptr;
            sqlite3_prepare_v2(db, "SELECT original_path, COALESCE(preview_rel, ''), COALESCE(rotation, 0) FROM photos WHERE id = ?;", -1, &st, nullptr);
            sqlite3_bind_int(st, 1, pid);
            if (sqlite3_step(st) == SQLITE_ROW) {
                orig = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
                prev_rel = reinterpret_cast<const char*>(sqlite3_column_text(st, 1));
                new_rot = (((sqlite3_column_int(st, 2) + delta_deg) % 360) + 360) % 360;
            }
            sqlite3_finalize(st);
            if (orig.empty()) return;
            sqlite3_prepare_v2(db, "UPDATE photos SET rotation = ? WHERE id = ?;", -1, &st, nullptr);
            sqlite3_bind_int(st, 1, new_rot);
            sqlite3_bind_int(st, 2, pid);
            sqlite3_step(st);
            sqlite3_finalize(st);
        }
        int y = 0; bool hg = false; double la = 0, lo = 0;
        read_exif_meta(orig, y, hg, la, lo, orient_deg);
        fs::path dst = prev_rel.empty() ? (previews_dir / (std::to_string(pid) + ".webp")) : (data_dir / prev_rel.substr(prev_rel[0] == '/' ? 1 : 0));
        save_webp_preview(orig, dst, orient_deg + new_rot);
    }

    static int read_pmtiles_max_zoom(const fs::path& p) {
        std::ifstream f(p, std::ios::binary);
        if (!f) return 14;
        char hdr[104] = {}; f.read(hdr, 104);
        if (f.gcount() >= 102 && std::string(hdr, 7) == "PMTiles") {
            int mz = int(static_cast<unsigned char>(hdr[101]));
            if (mz >= 4 && mz <= 18) return mz;
        }
        return 14;
    }

    RegionLookup lookup_region(double lat, double lon, const std::string& level = "admin_1") {
        RegionLookup res;
        if (!fs::exists(gpkg_path)) return res;
        GDALDataset* ds = static_cast<GDALDataset*>(GDALOpenEx(gpkg_path.string().c_str(), GDAL_OF_VECTOR | GDAL_OF_READONLY, nullptr, nullptr, nullptr));
        if (!ds) return res;
        OGRLayer* lyr = ds->GetLayer(0);
        if (lyr) {
            OGRPoint pt(lon, lat); lyr->SetSpatialFilter(&pt); lyr->ResetReading();
            OGRFeature* feat = nullptr;
            while ((feat = lyr->GetNextFeature()) != nullptr) {
                const char* lvl = feat->GetFieldAsString("level");
                const char* code = feat->GetFieldAsString("code");
                const char* name = feat->GetFieldAsString("name");
                if (lvl && std::string(lvl) == level && code && *code) {
                    res.found = true; res.code = code; res.name = name ? name : code; res.level = lvl;
                    fs::path rp = regions_dir / (res.code + ".pmtiles");
                    res.downloaded = fs::exists(rp);
                    res.max_zoom = res.downloaded ? read_pmtiles_max_zoom(rp) : 0;
                    res.contours_downloaded = fs::exists(contours_dir / (res.code + ".pmtiles"));
                    OGRFeature::DestroyFeature(feat); break;
                }
                OGRFeature::DestroyFeature(feat);
            }
        }
        GDALClose(ds); return res;
    }

    std::vector<DownloadedRegion> list_downloaded_regions() {
        std::vector<DownloadedRegion> out;
        std::map<std::string, std::string> names;
        {
            std::lock_guard<std::mutex> lk(db_mtx);
            sqlite3_stmt* st = nullptr;
            if (sqlite3_prepare_v2(db, "SELECT code, name FROM downloaded_regions;", -1, &st, nullptr) == SQLITE_OK) {
                while (sqlite3_step(st) == SQLITE_ROW) {
                    const char* c = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
                    const char* n = reinterpret_cast<const char*>(sqlite3_column_text(st, 1));
                    if (c) names[c] = n ? n : c;
                }
                sqlite3_finalize(st);
            }
        }
        if (fs::exists(regions_dir)) {
            for (const auto& entry : fs::directory_iterator(regions_dir)) {
                if (entry.path().extension() != ".pmtiles") continue;
                std::string code = entry.path().stem().string();
                DownloadedRegion dr{code, names.count(code) ? names[code] : code, fs::file_size(entry.path()), 0, read_pmtiles_max_zoom(entry.path())};
                fs::path cp = contours_dir / (code + ".pmtiles");
                if (fs::exists(cp)) dr.contours_size_bytes = fs::file_size(cp);
                out.push_back(std::move(dr));
            }
        }
        return out;
    }

    bool download_region(const std::string& code, const std::string& name, const std::string& level = "admin_1", int maxzoom = 14) {
        if (code.empty()) return false;
        fs::path out_pm = regions_dir / (code + ".pmtiles");
        if (fs::exists(out_pm) && fs::file_size(out_pm) > 4096 && read_pmtiles_max_zoom(out_pm) >= maxzoom) return true;

        auto fail = [&](const std::string& msg) {
            const std::string full = "Ошибка загрузки карты: " + msg;
            set_progress(full, 0, false);
            std::cerr << "[PMTiles ERR] " << full << std::endl;
            return false;
        };
        auto status_text = [](int rc) -> std::string {
            if (rc == -1) return "не удалось запустить процесс";
#ifdef _WIN32
            return "код " + std::to_string(rc);
#else
            if (WIFEXITED(rc)) return "код выхода " + std::to_string(WEXITSTATUS(rc));
            if (WIFSIGNALED(rc)) return "сигнал " + std::to_string(WTERMSIG(rc));
            return "непредвиденный статус " + std::to_string(rc);
#endif
        };

        set_progress("Карта: " + name, 10, true);
        const char* env_url = std::getenv("PROTOMAPS_BUILD_URL");
        std::string src_url, url_error;
        if (env_url && *env_url) {
            src_url = env_url;
        } else {
            const std::time_t now = std::time(nullptr);
            for (int day_offset = 0; day_offset < 7 && src_url.empty(); ++day_offset) {
                const std::time_t day = now - static_cast<std::time_t>(day_offset) * 24 * 60 * 60;
                std::tm tmv{};
#ifdef _WIN32
                localtime_s(&tmv, &day);
#else
                localtime_r(&day, &tmv);
#endif
                std::ostringstream date;
                date << std::put_time(&tmv, "%Y%m%d");
                const std::string candidate = "https://build.protomaps.com/" + date.str() + ".pmtiles";
#ifdef _WIN32
                const std::string head_cmd = "curl -sfI \"" + candidate + "\" > NUL 2>&1";
#else
                const std::string head_cmd = "curl -sfI \"" + candidate + "\" > /dev/null 2>&1";
#endif
                const int head_rc = run_shell_cmd(head_cmd);
                if (head_rc == 0) {
                    src_url = candidate;
                } else {
                    url_error = candidate + " (" + status_text(head_rc) + ")";
                    std::cerr << "[Protomaps HEAD] недоступна сборка " << url_error << std::endl;
                }
            }
            if (src_url.empty())
                return fail("не найдена доступная сборка Protomaps за последние 7 дней; последняя проверка: " + url_error);
        }

        std::error_code ec;
        if (!fs::is_regular_file(pmtiles_bin, ec))
            return fail("не найден исполняемый файл tools/pmtiles: " + pmtiles_bin.string());
#ifndef _WIN32
        const auto exec_mask = fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec;
        if ((fs::status(pmtiles_bin, ec).permissions() & exec_mask) == fs::perms::none)
            return fail("у tools/pmtiles нет права на запуск: " + pmtiles_bin.string());
#endif

        fs::path gj = geojson_dir / (code + ".geojson");
        fs::path tmp_pm = regions_dir / (code + ".pmtiles.tmp");
        std::error_code ec_rm; fs::remove(tmp_pm, ec_rm);
        std::string cmd = "\"" + pmtiles_bin.string() + "\" extract \"" + src_url + "\" \"" + tmp_pm.string() + "\" --maxzoom=" + std::to_string(maxzoom);
        if (fs::exists(gj)) cmd += " --region=\"" + gj.string() + "\"";
        std::cerr << "[PMTiles CMD] " << cmd << std::endl;
        const int rc = run_shell_cmd(cmd);
        if (rc != 0)
            return fail("pmtiles extract завершился с " + status_text(rc) + "; источник: " + src_url);
        bool ok = fs::exists(tmp_pm) && fs::file_size(tmp_pm) > 4096;
        if (!ok) return fail("pmtiles extract не создал файл " + tmp_pm.string());
        fs::remove(out_pm, ec_rm); fs::rename(tmp_pm, out_pm, ec_rm); ok = fs::exists(out_pm);
        if (!ok) return fail("не удалось переименовать временный файл " + tmp_pm.string());
        {
            std::lock_guard<std::mutex> lk(db_mtx);
            sqlite3_stmt* st = nullptr;
            sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO downloaded_regions(code, name, level, downloaded_at) VALUES (?, ?, ?, datetime('now'));", -1, &st, nullptr);
            sqlite3_bind_text(st, 1, code.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 2, name.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 3, level.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_step(st); sqlite3_finalize(st);
            reload_archives();
        }
        set_progress("", 0, false); return true;
    }

    void delete_region(const std::string& code) {
        reload_archives();
        std::error_code ec;
        fs::remove(regions_dir / (code + ".pmtiles"), ec);
        fs::remove(contours_dir / (code + ".pmtiles"), ec);
        std::lock_guard<std::mutex> lk(db_mtx);
        sqlite3_stmt* st = nullptr;
        sqlite3_prepare_v2(db, "DELETE FROM downloaded_regions WHERE code = ?;", -1, &st, nullptr);
        sqlite3_bind_text(st, 1, code.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_step(st); sqlite3_finalize(st);
    }

    // Экспорт пользовательских метаданных (теги, год, координаты, поворот) фото
    // из папки folder в photomap_meta.json в корне этой папки.
    void export_folder_meta(const std::string& folder) {
        if (folder.empty()) return;
        std::error_code ec;
        fs::path root = fs::weakly_canonical(u8_to_path(folder), ec);
        if (ec) root = u8_to_path(folder);
        std::string pref = path_to_u8(root);
        if (!pref.empty() && pref.back() != '/' && pref.back() != '\\') pref += fs::path::preferred_separator;

        CPLJSONDocument doc;
        CPLJSONObject root_obj = doc.GetRoot();
        root_obj.Add("version", 1);
        CPLJSONObject photos_obj;
        int count = 0;
        {
            std::lock_guard<std::mutex> lk(db_mtx);
            sqlite3_stmt* st = nullptr;
            if (sqlite3_prepare_v2(db, "SELECT original_path, COALESCE(tags, ''), COALESCE(year, 0), lat, lon, COALESCE(rotation, 0) FROM photos;", -1, &st, nullptr) == SQLITE_OK) {
                while (sqlite3_step(st) == SQLITE_ROW) {
                    const char* op = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
                    std::string sop = op ? op : "";
                    if (sop.compare(0, pref.size(), pref) != 0) continue;
                    std::string tags = reinterpret_cast<const char*>(sqlite3_column_text(st, 1));
                    int year = sqlite3_column_int(st, 2);
                    bool has_loc = sqlite3_column_type(st, 3) != SQLITE_NULL && sqlite3_column_type(st, 4) != SQLITE_NULL;
                    double lat = has_loc ? sqlite3_column_double(st, 3) : 0.0;
                    double lon = has_loc ? sqlite3_column_double(st, 4) : 0.0;
                    int rotation = sqlite3_column_int(st, 5);
                    if (tags.empty() && year <= 0 && !has_loc && rotation == 0) continue;
                    std::string rel = path_to_u8(fs::path(sop).lexically_relative(root));
                    std::replace(rel.begin(), rel.end(), '\\', '/');
                    CPLJSONObject po;
                    if (!tags.empty()) po.Add("tags", tags.c_str());
                    if (year > 0) po.Add("year", year);
                    if (has_loc) {
                        po.Add("lat", lat);
                        po.Add("lon", lon);
                        po.Add("has_loc", true);
                    }
                    if (rotation != 0) po.Add("rotation", rotation);
                    photos_obj.AddNoSplitName(rel, po);
                    ++count;
                }
                sqlite3_finalize(st);
            }
        }
        root_obj.Add("photos", photos_obj);
        fs::path out = root / "photomap_meta.json";
        if (count == 0) { fs::remove(out, ec); return; }
        std::string tmp = out.string() + ".tmp";
        if (!doc.Save(tmp.c_str())) {
            std::cerr << "[Meta] не удалось записать " << tmp << std::endl;
            return;
        }
        fs::rename(tmp, out, ec);
        if (ec) { fs::remove(out, ec); fs::rename(tmp, out, ec); }
    }

    // Импорт photomap_meta.json из папки folder в SQLite. При смене поворота
    // перегенерирует .webp-превью фото.
    void import_folder_meta(const std::string& folder) {
        if (folder.empty()) return;
        std::error_code ec;
        fs::path meta = u8_to_path(folder) / "photomap_meta.json";
        if (!fs::exists(meta, ec)) return;
        CPLJSONDocument doc;
        if (!doc.Load(meta.string().c_str())) {
            std::cerr << "[Meta] не удалось прочитать " << meta.string() << std::endl;
            return;
        }
        CPLJSONObject photos_obj = doc.GetRoot().GetObj("photos");
        if (!photos_obj.IsValid()) return;
        fs::path root = fs::weakly_canonical(u8_to_path(folder), ec);
        if (ec) root = u8_to_path(folder);
        for (const auto& po : photos_obj.GetChildren()) {
            std::string rel = po.GetName();
            std::string orig = path_to_u8(root / u8_to_path(rel));
            std::string tags = po.GetString("tags", "");
            int year = po.GetInteger("year", 0);
            bool has_loc = po.GetBool("has_loc", false);
            double lat = po.GetDouble("lat", 0.0);
            double lon = po.GetDouble("lon", 0.0);
            int rotation = po.GetInteger("rotation", 0);
            rotation = ((rotation % 360) + 360) % 360;
            std::string cur_tags, prev_rel;
            int cur_year = 0, cur_rot = 0; bool cur_loc = false;
            int pid = 0;
            {
                std::lock_guard<std::mutex> lk(db_mtx);
                sqlite3_stmt* st = nullptr;
                sqlite3_prepare_v2(db, "SELECT id, COALESCE(tags, ''), COALESCE(year, 0), lat, lon, COALESCE(rotation, 0), COALESCE(preview_rel, '') FROM photos WHERE original_path = ?;", -1, &st, nullptr);
                sqlite3_bind_text(st, 1, orig.c_str(), -1, SQLITE_TRANSIENT);
                if (sqlite3_step(st) == SQLITE_ROW) {
                    pid = sqlite3_column_int(st, 0);
                    cur_tags = reinterpret_cast<const char*>(sqlite3_column_text(st, 1));
                    cur_year = sqlite3_column_int(st, 2);
                    cur_loc = sqlite3_column_type(st, 3) != SQLITE_NULL && sqlite3_column_type(st, 4) != SQLITE_NULL;
                    cur_rot = sqlite3_column_int(st, 5);
                    prev_rel = reinterpret_cast<const char*>(sqlite3_column_text(st, 6));
                }
                sqlite3_finalize(st);
                if (pid == 0) continue;
                if (!tags.empty() && tags != cur_tags) {
                    sqlite3_prepare_v2(db, "UPDATE photos SET tags = ? WHERE id = ?;", -1, &st, nullptr);
                    sqlite3_bind_text(st, 1, tags.c_str(), -1, SQLITE_TRANSIENT);
                    sqlite3_bind_int(st, 2, pid);
                    sqlite3_step(st); sqlite3_finalize(st);
                }
                if (year > 0 && year != cur_year) {
                    sqlite3_prepare_v2(db, "UPDATE photos SET year = ? WHERE id = ?;", -1, &st, nullptr);
                    sqlite3_bind_int(st, 1, year); sqlite3_bind_int(st, 2, pid);
                    sqlite3_step(st); sqlite3_finalize(st);
                }
                if (has_loc) {
                    sqlite3_prepare_v2(db, "UPDATE photos SET lat = ?, lon = ? WHERE id = ?;", -1, &st, nullptr);
                    sqlite3_bind_double(st, 1, lat); sqlite3_bind_double(st, 2, lon); sqlite3_bind_int(st, 3, pid);
                    sqlite3_step(st); sqlite3_finalize(st);
                }
                if (rotation != cur_rot) {
                    sqlite3_prepare_v2(db, "UPDATE photos SET rotation = ? WHERE id = ?;", -1, &st, nullptr);
                    sqlite3_bind_int(st, 1, rotation); sqlite3_bind_int(st, 2, pid);
                    sqlite3_step(st); sqlite3_finalize(st);
                }
            }
            if (rotation != cur_rot) {
                int orient_deg = 0, y = 0; bool hg = false; double la = 0, lo = 0;
                read_exif_meta(orig, y, hg, la, lo, orient_deg);
                fs::path dst = prev_rel.empty() ? (previews_dir / (std::to_string(pid) + ".webp")) : (data_dir / prev_rel.substr(prev_rel[0] == '/' ? 1 : 0));
                save_webp_preview(orig, dst, orient_deg + rotation);
            }
        }
    }

    void index_folder(const std::string& folder, bool auto_download = false) {
        std::error_code ec;
        fs::path root = u8_to_path(folder);
        if (!fs::exists(root, ec)) {
            std::cerr << "[Index] root=" << folder << " error=" << ec.message() << " (папка не найдена или диск не примонтирован)" << std::endl;
            set_progress("Ошибка: папка не найдена или диск не примонтирован", 0, false);
            return;
        }
        std::vector<fs::path> files;
        for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec);
             it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (ec || !it->is_regular_file()) continue;
            std::string ext = it->path().extension().string();
            std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
            if (ext == ".jpg" || ext == ".jpeg" || ext == ".png" || ext == ".webp" || ext == ".heic" || ext == ".heif")
                files.push_back(fs::weakly_canonical(it->path(), ec));
        }
        std::set<std::pair<std::string, std::string>> needed;
        int total = int(files.size());
        for (int i = 0; i < total; ++i) {
            set_progress("Индексация (" + std::to_string(i + 1) + "/" + std::to_string(total) + ")", total ? (i * 100 / total) : 100, true);
            int year = 0, orient = 0, pid = 0, rot = 0;
            bool has_gps = false; double lat = 0.0, lon = 0.0;
            read_exif_meta(files[i], year, has_gps, lat, lon, orient);
            {
                std::lock_guard<std::mutex> lk(db_mtx);
                sqlite3_stmt* st = nullptr;
                sqlite3_prepare_v2(db, "SELECT id, COALESCE(rotation, 0) FROM photos WHERE original_path = ?;", -1, &st, nullptr);
                sqlite3_bind_text(st, 1, path_to_u8(files[i]).c_str(), -1, SQLITE_TRANSIENT);
                if (sqlite3_step(st) == SQLITE_ROW) { pid = sqlite3_column_int(st, 0); rot = sqlite3_column_int(st, 1); }
                sqlite3_finalize(st);
                if (pid != 0 && year > 0) {
                    sqlite3_prepare_v2(db, "UPDATE photos SET year = ? WHERE id = ? AND (year IS NULL OR year = 0);", -1, &st, nullptr);
                    sqlite3_bind_int(st, 1, year); sqlite3_bind_int(st, 2, pid);
                    sqlite3_step(st); sqlite3_finalize(st);
                }
                if (pid == 0) {
                    sqlite3_prepare_v2(db, "INSERT INTO photos(original_path, year, lat, lon) VALUES (?, ?, ?, ?);", -1, &st, nullptr);
                    sqlite3_bind_text(st, 1, path_to_u8(files[i]).c_str(), -1, SQLITE_TRANSIENT);
                    if (year > 0) sqlite3_bind_int(st, 2, year); else sqlite3_bind_null(st, 2);
                    if (has_gps) { sqlite3_bind_double(st, 3, lat); sqlite3_bind_double(st, 4, lon); }
                    else { sqlite3_bind_null(st, 3); sqlite3_bind_null(st, 4); }
                    sqlite3_step(st); sqlite3_finalize(st);
                    pid = int(sqlite3_last_insert_rowid(db));
                    std::string rel = "/previews/" + std::to_string(pid) + ".webp";
                    sqlite3_prepare_v2(db, "UPDATE photos SET preview_rel = ? WHERE id = ?;", -1, &st, nullptr);
                    sqlite3_bind_text(st, 1, rel.c_str(), -1, SQLITE_TRANSIENT);
                    sqlite3_bind_int(st, 2, pid);
                    sqlite3_step(st); sqlite3_finalize(st);
                }
            }
            fs::path prev_dst = previews_dir / (std::to_string(pid) + ".webp");
            if (!fs::exists(prev_dst)) save_webp_preview(files[i], prev_dst, orient + rot);
            if (auto_download && has_gps) {
                auto reg = lookup_region(lat, lon, "admin_1");
                if (reg.found && !reg.downloaded) needed.insert({reg.code, reg.name});
            }
        }
        std::string pref = path_to_u8(fs::weakly_canonical(root, ec));
        if (!pref.empty() && pref.back() != '/' && pref.back() != '\\') pref += fs::path::preferred_separator;
        std::vector<std::pair<int, std::string>> to_remove;
        {
            std::lock_guard<std::mutex> lk(db_mtx);
            sqlite3_stmt* st = nullptr;
            if (sqlite3_prepare_v2(db, "SELECT id, original_path, COALESCE(preview_rel, '') FROM photos;", -1, &st, nullptr) == SQLITE_OK) {
                while (sqlite3_step(st) == SQLITE_ROW) {
                    int id = sqlite3_column_int(st, 0);
                    const char* op = reinterpret_cast<const char*>(sqlite3_column_text(st, 1));
                    const char* pr = reinterpret_cast<const char*>(sqlite3_column_text(st, 2));
                    std::string sop = op ? op : "";
                    if (!pref.empty() && sop.compare(0, pref.size(), pref) == 0 && !fs::exists(u8_to_path(sop))) {
                        to_remove.push_back({id, pr ? pr : ""});
                    }
                }
                sqlite3_finalize(st);
            }
            for (const auto& item : to_remove) {
                sqlite3_prepare_v2(db, "DELETE FROM photos WHERE id = ?;", -1, &st, nullptr);
                sqlite3_bind_int(st, 1, item.first);
                sqlite3_step(st); sqlite3_finalize(st);
                if (!item.second.empty()) fs::remove(data_dir / item.second.substr(item.second[0] == '/' ? 1 : 0), ec);
            }
        }
        for (const auto& kv : needed) download_region(kv.first, kv.second, "admin_1", 14);
        import_folder_meta(folder);
        set_progress("", 0, false);
    }

    uintmax_t get_dem_cache_bytes() const {
        uintmax_t sum = 0; std::error_code ec;
        if (fs::exists(dem_cache_dir))
            for (const auto& e : fs::recursive_directory_iterator(dem_cache_dir, ec))
                if (e.is_regular_file()) sum += e.file_size(ec);
        return sum;
    }
    void clear_dem_cache() {
        std::error_code ec;
        if (fs::exists(dem_cache_dir))
            for (const auto& e : fs::directory_iterator(dem_cache_dir, ec)) fs::remove_all(e.path(), ec);
    }

    bool build_region_contours(const std::string& code, int step_m = 10, int maxzoom = 14) {
        fs::path gj = geojson_dir / (code + ".geojson");
        if (!fs::exists(gj)) return false;
        fs::path out_pm = contours_dir / (code + ".pmtiles");

        GDALDataset* ds = static_cast<GDALDataset*>(GDALOpenEx(gj.string().c_str(), GDAL_OF_VECTOR | GDAL_OF_READONLY, nullptr, nullptr, nullptr));
        if (!ds) return false;
        OGREnvelope env;
        OGRLayer* lyr = ds->GetLayer(0);
        if (!lyr || lyr->GetExtent(&env, TRUE) != OGRERR_NONE) { GDALClose(ds); return false; }
        GDALClose(ds);

        int lon0 = int(std::floor(env.MinX)), lon1 = int(std::floor(env.MaxX));
        int lat0 = int(std::floor(env.MinY)), lat1 = int(std::floor(env.MaxY));
        std::vector<fs::path> tifs;
        int total_tiles = (lon1 - lon0 + 1) * (lat1 - lat0 + 1), done = 0;

        for (int la = lat0; la <= lat1; ++la) {
            for (int lo = lon0; lo <= lon1; ++lo) {
                ++done;
                set_progress("Загрузка DEM (" + std::to_string(done) + "/" + std::to_string(total_tiles) + ")", std::min(45, done * 45 / std::max(1, total_tiles)), true);
                char ns = la >= 0 ? 'N' : 'S', ew = lo >= 0 ? 'E' : 'W';
                char tname[128];
                snprintf(tname, sizeof(tname), "Copernicus_DSM_COG_10_%c%02d_00_%c%03d_00_DEM", ns, std::abs(la), ew, std::abs(lo));
                fs::path tif = dem_cache_dir / (std::string(tname) + ".tif");
                if (!fs::exists(tif) || fs::file_size(tif) < 1024) {
                    std::string host = std::string("copernicus-dem-30m.s3.") + "amazonaws.com";
                    std::string url = std::string("ht") + "tps://" + host + "/" + tname + "/" + tname + ".tif";
                    CURL* c = curl_easy_init();
                    if (c) {
                        FILE* fp = std::fopen(tif.string().c_str(), "wb");
                        curl_easy_setopt(c, CURLOPT_URL, url.c_str());
                        curl_easy_setopt(c, CURLOPT_WRITEDATA, fp);
                        curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
                        curl_easy_setopt(c, CURLOPT_TIMEOUT, 60L);
                        CURLcode res = curl_easy_perform(c);
                        long hc = 0; curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &hc); curl_easy_cleanup(c);
                        if (fp) std::fclose(fp);
                        if (res != CURLE_OK || hc != 200) fs::remove(tif);
                    }
                }
                if (fs::exists(tif) && fs::file_size(tif) > 1024) tifs.push_back(tif);
            }
        }
        if (tifs.empty()) { set_progress("", 0, false); return false; }

        fs::path tmp = fs::temp_directory_path() / ("dem_cpp_" + code);
        fs::remove_all(tmp); fs::create_directories(tmp);
        fs::path vrt = tmp / "m.vrt", clip = tmp / "c.tif", gpkg = tmp / "c.gpkg", gjson = tmp / "c.geojson", mb = tmp / "c.mbtiles";

        std::string cmd_vrt = "gdalbuildvrt \"" + vrt.string() + "\"";
        for (const auto& t : tifs) cmd_vrt += " \"" + t.string() + "\"";
        set_progress("Обрезка и нарезка высот...", 65, true);
        std::string c1 = "gdalwarp -cutline \"" + gj.string() + "\" -crop_to_cutline -dstnodata -32768 \"" + vrt.string() + "\" \"" + clip.string() + "\"";
        std::string c2 = "gdal_contour -a ele -i " + std::to_string(step_m) + " -snodata -32768 \"" + clip.string() + "\" \"" + gpkg.string() + "\"";
        std::string c3 = "ogr2ogr -f GeoJSON \"" + gjson.string() + "\" \"" + gpkg.string() + "\"";
        std::string c4 = "tippecanoe -o \"" + mb.string() + "\" -Z9 -z" + std::to_string(maxzoom) + " -l contours --drop-densest-as-needed --force \"" + gjson.string() + "\"";
        std::string c5 = "\"" + pmtiles_bin.string() + "\" convert \"" + mb.string() + "\" \"" + out_pm.string() + "\"";

        bool ok = (run_shell_cmd(cmd_vrt) == 0 && run_shell_cmd(c1) == 0 && run_shell_cmd(c2) == 0 &&
                   run_shell_cmd(c3) == 0 && run_shell_cmd(c4) == 0 && run_shell_cmd(c5) == 0 && fs::exists(out_pm));
        fs::remove_all(tmp);
        if (ok) { reload_archives(); clear_dem_cache(); }
        set_progress("", 0, false); return ok;
    }
};
