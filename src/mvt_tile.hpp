#pragma once
#include <vtzero/vector_tile.hpp>
#include <zlib.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

struct MvtPoly {
    int order = 0; // 0=earth, 1=landuse/natural, 2=water, 3=buildings
    std::string_view layer, kind, kind_detail;
    std::vector<std::vector<std::pair<float, float>>> rings;
};

struct MvtLine {
    std::string_view layer, kind, kind_detail;
    std::vector<std::vector<std::pair<float, float>>> paths;
};

struct MvtLabel {
    std::string text;
    float x = 0.0f, y = 0.0f;
    float angle = 0.0f;
    bool is_road = false;
    bool is_contour = false;
    bool is_house = false;
    bool is_poi = false;
    bool is_water = false;
    uint8_t poi_cat = 0; // 1=культура, 2=природа, 3=транспорт, 4=храм, 5=еда/городское
};

struct DecodedTile {
    uint32_t extent = 4096;
    std::vector<MvtPoly> polys;
    std::vector<MvtLine> lines;
    std::vector<MvtLabel> labels;
};

inline std::string gunzip_bytes(const std::string& src) {
    if (src.size() < 2) return {};
    if (static_cast<unsigned char>(src[0]) != 0x1f || static_cast<unsigned char>(src[1]) != 0x8b) return src;
    z_stream zs{};
    if (inflateInit2(&zs, 16 + MAX_WBITS) != Z_OK) return {};
    zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(src.data()));
    zs.avail_in = static_cast<uInt>(src.size());
    std::string out;
    char buf[32768];
    int ret = Z_OK;
    while (ret == Z_OK) {
        zs.next_out = reinterpret_cast<Bytef*>(buf);
        zs.avail_out = sizeof(buf);
        ret = inflate(&zs, 0);
        if (out.size() < zs.total_out) out.append(buf, zs.total_out - out.size());
    }
    inflateEnd(&zs);
    return (ret == Z_STREAM_END) ? out : std::string{};
}

inline std::string_view prop_str(const vtzero::property_value& v) {
    if (v.type() == vtzero::property_value_type::string_value) {
        auto sv = v.string_value();
        return std::string_view(sv.data(), sv.size());
    }
    return {};
}

inline std::string_view intern_mvt_text(std::string_view s) {
    if (s.empty()) return {};
    static std::mutex mtx;
    static std::set<std::string> storage;
    std::lock_guard<std::mutex> lk(mtx);
    return std::string_view(*storage.emplace(std::string(s)).first);
}

inline std::string prop_ele(const vtzero::property_value& v) {
    switch (v.type()) {
        case vtzero::property_value_type::int_value: return std::to_string(v.int_value());
        case vtzero::property_value_type::sint_value: return std::to_string(v.sint_value());
        case vtzero::property_value_type::uint_value: return std::to_string(v.uint_value());
        case vtzero::property_value_type::float_value: return std::to_string(int(std::lround(v.float_value())));
        case vtzero::property_value_type::double_value: return std::to_string(int(std::lround(v.double_value())));
        case vtzero::property_value_type::string_value: {
            auto sv = v.string_value();
            return std::string(sv.data(), sv.size());
        }
        default: break;
    }
    return {};
}

inline std::string_view translate_place_ru(const std::string_view s) {
    static const std::unordered_map<std::string_view, std::string_view> dict = {
        {"Russia","Россия"},{"Belarus","Беларусь"},{"Ukraine","Украина"},{"Kazakhstan","Казахстан"},
        {"Georgia","Грузия"},{"Armenia","Армения"},{"Azerbaijan","Азербайджан"},{"Uzbekistan","Узбекистан"},
        {"Finland","Финляндия"},{"Estonia","Эстония"},{"Latvia","Латвия"},{"Lithuania","Литва"},
        {"Poland","Польша"},{"Germany","Германия"},{"France","Франция"},{"Italy","Италия"},
        {"Spain","Испания"},{"United Kingdom","Великобритания"},{"Turkey","Турция"},{"Egypt","Египет"},
        {"China","Китай"},{"Japan","Япония"},{"India","Индия"},{"Thailand","Таиланд"},
        {"United States","США"},{"Canada","Канада"},{"Brazil","Бразилия"},{"Australia","Австралия"},
        {"Moscow","Москва"},{"Saint Petersburg","Санкт-Петербург"},{"Minsk","Минск"},{"Kyiv","Киев"},
        {"Astana","Астана"},{"Almaty","Алматы"},{"Tbilisi","Тбилиси"},{"Yerevan","Ереван"},
        {"Baku","Баку"},{"Tashkent","Ташкент"},{"Istanbul","Стамбул"},{"Antalya","Анталья"},
        {"Berlin","Берлин"},{"Paris","Париж"},{"Rome","Рим"},{"Madrid","Мадрид"},
        {"London","Лондон"},{"Warsaw","Варшава"},{"Prague","Прага"},{"Vienna","Вена"},
        {"Helsinki","Хельсинки"},{"Tallinn","Таллин"},{"Riga","Рига"},{"Vilnius","Вильнюс"},
        {"Tokyo","Токио"},{"Mount Fuji","Гора Фудзи"},{"富士山","Гора Фудзи"},{"Fuji","Фудзи"},{"Beijing","Пекин"},{"Bangkok","Бангкок"},{"Dubai","Дубай"}
    };
    auto it = dict.find(s);
    return (it != dict.end()) ? it->second : s;
}

inline bool is_admin_en_duplicate(const std::string_view s) {
    static const char* suffixes[] = {" District", " Okrug", " Rayon", " Oblast", " Krai", " Republic"};
    for (const char* suf : suffixes) {
        const size_t sl = std::strlen(suf);
        if (s.size() > sl && s.substr(s.size() - sl) == suf) return true;
    }
    return false;
}

inline bool is_valid_place_kind(const std::string_view k) {
    static const std::set<std::string_view> allowed = {
        "country", "region", "state", "province",
        "city", "town", "village", "hamlet",
        "suburb", "borough", "district", "quarter", "neighbourhood"
    };
    return allowed.count(k) > 0;
}

inline uint8_t classify_poi(const std::string_view kind, const std::string_view kd) {
    static const std::set<std::string_view> c1 = {"museum","gallery","monument","memorial","castle","ruins","viewpoint","attraction","theatre","cinema","library"};
    static const std::set<std::string_view> c2 = {"park","garden","nature_reserve","beach","peak","zoo"};
    static const std::set<std::string_view> c3 = {"station","railway_station","subway_entrance","airport","aerodrome","ferry_terminal"};
    static const std::set<std::string_view> c4 = {"place_of_worship","church","cathedral","mosque"};
    static const std::set<std::string_view> c5 = {"cafe","restaurant","hotel","stadium"};
    static const std::set<std::string_view> c6 = {"supermarket","mall","convenience","department_store","marketplace","bakery","clothes","hardware","pharmacy"};
    static const std::set<std::string_view> c7 = {"hospital","clinic","school","kindergarten","college","university","post_office","bank","police","townhall","fuel","parking"};
    if (c1.count(kind) || c1.count(kd)) return 1;
    if (c2.count(kind) || c2.count(kd)) return 2;
    if (c3.count(kind) || c3.count(kd)) return 3;
    if (c4.count(kind) || c4.count(kd)) return 4;
    if (c5.count(kind) || c5.count(kd)) return 5;
    if (kind == "shop" || c6.count(kind) || c6.count(kd)) return 6;
    if (c7.count(kind) || c7.count(kd)) return 7;
    return 0;
}

inline DecodedTile decode_mvt(const std::string& raw_gz) {
    DecodedTile dt;
    std::string raw = gunzip_bytes(raw_gz);
    if (raw.empty()) return dt;

    vtzero::vector_tile tile(raw);
    while (auto layer = tile.next_layer()) {
        const std::string_view lname(layer.name().data(), layer.name().size());
        dt.extent = layer.extent();
        int p_ord = -1;
        if (lname == "earth") p_ord = 0;
        else if (lname == "landuse" || lname == "natural") p_ord = 1;
        else if (lname == "water") p_ord = 2;
        else if (lname == "buildings" || lname == "building") p_ord = 3;

        while (auto feat = layer.next_feature()) {
            const auto geom_type = feat.geometry_type();
            const bool is_polygon = geom_type == vtzero::GeomType::POLYGON && p_ord >= 0;
            const bool is_line = geom_type == vtzero::GeomType::LINESTRING;
            const bool is_point = geom_type == vtzero::GeomType::POINT;
            const bool is_poi_pt = is_point && lname == "pois";
            const bool is_transit_ln = is_line && lname == "transit";
            const bool is_water_lbl = (is_point || is_line) && lname == "water";
            const bool want_names = (is_line && (lname == "roads" || is_water_lbl)) ||
                (is_point && (lname == "places" || lname == "buildings" || is_poi_pt || is_water_lbl));
            const bool want_house = (is_polygon && p_ord == 3) || (is_point && lname == "buildings");
            const bool want_ele = (is_line && lname == "contours") || is_poi_pt;

            std::string_view kind, kd, name_ru, name_en, name_def, house_num;
            std::string ele_val;
            feat.for_each_property([&](const vtzero::property& p) {
                const std::string_view k(p.key().data(), p.key().size());
                if ((is_polygon || (is_line && (lname == "roads" || is_transit_ln)) || (is_point && (lname == "places" || lname == "buildings" || is_poi_pt))) &&
                    (k == "kind" || k == "pmap:kind")) kind = prop_str(p.value());
                else if ((is_polygon || (is_line && (lname == "roads" || is_transit_ln)) || (is_point && (lname == "places" || is_poi_pt))) && k == "kind_detail") kd = prop_str(p.value());
                else if (want_names && (k == "name:ru" || k == "pgf:name:ru" || k == "name_ru")) { auto v = prop_str(p.value()); if (!v.empty()) name_ru = v; }
                else if (want_names && (k == "name:en" || k == "pgf:name:en")) name_en = prop_str(p.value());
                else if (want_names && k == "name") name_def = prop_str(p.value());
                else if (want_ele && (k == "ele" || k == "height")) ele_val = prop_ele(p.value());
                else if (want_house && (k == "addr:housenumber" || k == "housenumber")) house_num = prop_str(p.value());
                return true;
            });

            std::string lbl;
            if (want_names) {
                const std::string_view fallback = !name_en.empty() ? name_en : name_def;
                if (!name_ru.empty()) lbl.assign(name_ru);
                else lbl.assign(translate_place_ru(fallback));
            }
            uint8_t poi_cat = 0;
            if (is_poi_pt) {
                poi_cat = classify_poi(kind, kd);
                if (poi_cat == 0 || lbl.empty()) { /* пропускаем неклассифицированные/безымянные POI */ }
                else if (kind == "peak" && !ele_val.empty()) lbl += " · " + ele_val + " м";
            }

            if (is_polygon) {
                int eff_ord = (lname == "water" && (kind == "earth" || kind == "land")) ? 0 : p_ord;
                MvtPoly poly{eff_ord, intern_mvt_text(lname), intern_mvt_text(kind), intern_mvt_text(kd), {}};
                struct PolyHandler {
                    MvtPoly& out;
                    std::vector<std::pair<float, float>> cur;
                    void ring_begin(uint32_t c) { cur.clear(); cur.reserve(c); }
                    void ring_point(vtzero::point pt) { cur.emplace_back(float(pt.x), float(pt.y)); }
                    void ring_end(vtzero::ring_type) { if (cur.size() >= 3) out.rings.push_back(std::move(cur)); }
                } h{poly, {}};
                vtzero::decode_polygon_geometry(feat.geometry(), h);
                if (!poly.rings.empty()) {
                    if (p_ord == 3 && !house_num.empty() && poly.rings[0].size() >= 3) {
                        double sx = 0, sy = 0;
                        for (const auto& pt : poly.rings[0]) { sx += pt.first; sy += pt.second; }
                        dt.labels.push_back({std::string(house_num), float(sx / poly.rings[0].size()), float(sy / poly.rings[0].size()), false, false, true});
                    }
                    dt.polys.push_back(std::move(poly));
                }
            } else if (is_line) {
                MvtLine line{intern_mvt_text(lname), intern_mvt_text(kind), intern_mvt_text(kd), {}};
                struct LineHandler {
                    MvtLine& out;
                    std::vector<std::pair<float, float>> cur;
                    void linestring_begin(uint32_t c) { cur.clear(); cur.reserve(c); }
                    void linestring_point(vtzero::point pt) { cur.emplace_back(float(pt.x), float(pt.y)); }
                    void linestring_end() { if (cur.size() >= 2) out.paths.push_back(std::move(cur)); }
                } h{line, {}};
                vtzero::decode_linestring_geometry(feat.geometry(), h);
                if (!line.paths.empty()) {
                    if (lname == "roads" && !lbl.empty()) {
                        size_t bp = 0, bi = 0; float blen = 0.0f;
                        for (size_t pi = 0; pi < line.paths.size(); ++pi) {
                            const auto& pts = line.paths[pi];
                            for (size_t i = 0; i + 1 < pts.size(); ++i) {
                                const float dx = pts[i + 1].first - pts[i].first;
                                const float dy = pts[i + 1].second - pts[i].second;
                                const float len = dx * dx + dy * dy;
                                if (len > blen) { blen = len; bp = pi; bi = i; }
                            }
                        }
                        if (blen >= 160.0f * 160.0f) {
                            const auto& p1 = line.paths[bp][bi];
                            const auto& p2 = line.paths[bp][bi + 1];
                            float ang = std::atan2(p2.second - p1.second, p2.first - p1.first);
                            const float pi_f = 3.14159265f;
                            if (ang > pi_f * 0.5f) ang -= pi_f;
                            else if (ang < -pi_f * 0.5f) ang += pi_f;
                            dt.labels.push_back({std::move(lbl), (p1.first + p2.first) * 0.5f, (p1.second + p2.second) * 0.5f, ang, true, false, false});
                        }
                    } else if (lname == "contours" && !ele_val.empty()) {
                        const auto& mid = line.paths[0][line.paths[0].size() / 2];
                        dt.labels.push_back({ele_val + " м", mid.first, mid.second, false, true});
                    } else if (is_water_lbl && !lbl.empty()) {
                        const auto& mid = line.paths[0][line.paths[0].size() / 2];
                        dt.labels.push_back({lbl, mid.first, mid.second, 0.0f, false, false, false, false, true, 0});
                    }
                    dt.lines.push_back(std::move(line));
                }
            } else if (is_point) {
                if (is_poi_pt && poi_cat > 0 && !lbl.empty()) {
                    struct PtHandler {
                        DecodedTile& out; const std::string& text; uint8_t cat;
                        void points_begin(uint32_t) {}
                        void points_point(vtzero::point pt) { out.labels.push_back({text, float(pt.x), float(pt.y), 0.0f, false, false, false, true, false, cat}); }
                        void points_end() {}
                    } h{dt, lbl, poi_cat};
                    vtzero::decode_point_geometry(feat.geometry(), h);
                } else if (is_water_lbl && !lbl.empty()) {
                    struct PtHandler {
                        DecodedTile& out; const std::string& text;
                        void points_begin(uint32_t) {}
                        void points_point(vtzero::point pt) { out.labels.push_back({text, float(pt.x), float(pt.y), 0.0f, false, false, false, false, true, 0}); }
                        void points_end() {}
                    } h{dt, lbl};
                    vtzero::decode_point_geometry(feat.geometry(), h);
                } else if (lname == "places" && !lbl.empty() && !is_admin_en_duplicate(lbl) && (is_valid_place_kind(kind) || is_valid_place_kind(kd))) {
                    struct PtHandler {
                        DecodedTile& out; const std::string& text;
                        void points_begin(uint32_t) {}
                        void points_point(vtzero::point pt) { out.labels.push_back({text, float(pt.x), float(pt.y), false, false, false}); }
                        void points_end() {}
                    } h{dt, lbl};
                    vtzero::decode_point_geometry(feat.geometry(), h);
                } else if (lname == "buildings" && (!house_num.empty() || (kind == "address" && !lbl.empty()))) {
                    const std::string_view htxt = !house_num.empty() ? house_num : std::string_view(lbl);
                    struct PtHandler {
                        DecodedTile& out; const std::string_view text;
                        void points_begin(uint32_t) {}
                        void points_point(vtzero::point pt) { out.labels.push_back({std::string(text), float(pt.x), float(pt.y), false, false, true}); }
                        void points_end() {}
                    } h{dt, htxt};
                    vtzero::decode_point_geometry(feat.geometry(), h);
                }
            }
        }
    }
    std::stable_sort(dt.polys.begin(), dt.polys.end(), [](const MvtPoly& a, const MvtPoly& b) {
        return a.order < b.order;
    });
    return dt;
}
