#include <wx/wx.h>
#include <wx/treelist.h>
#include <condition_variable>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <wx/glcanvas.h>
#ifdef _WIN32
  #include <windows.h>
  #include <GL/gl.h>
#else
  #include <GL/gl.h>
  #include <GL/glx.h>
  #include <EGL/egl.h>
#endif
#ifdef _WIN32
// Системный <GL/gl.h> в Windows ограничен OpenGL 1.1 — константы FBO/RBO
// (из glext) отсутствуют, определяем их вручную.
  #ifndef GL_FRAMEBUFFER
    #define GL_FRAMEBUFFER 0x8D40
  #endif
  #ifndef GL_RENDERBUFFER
    #define GL_RENDERBUFFER 0x8D41
  #endif
  #ifndef GL_RGBA8
    #define GL_RGBA8 0x8058
  #endif
  #ifndef GL_COLOR_ATTACHMENT0
    #define GL_COLOR_ATTACHMENT0 0x8CE0
  #endif
  #ifndef GL_DEPTH24_STENCIL8
    #define GL_DEPTH24_STENCIL8 0x88F0
  #endif
  #ifndef GL_DEPTH_STENCIL_ATTACHMENT
    #define GL_DEPTH_STENCIL_ATTACHMENT 0x821A
  #endif
  #ifndef GL_FRAMEBUFFER_COMPLETE
    #define GL_FRAMEBUFFER_COMPLETE 0x8CD5
  #endif
#endif
#include <wx/rawbmp.h>
#include <wx/dcbuffer.h>
#include <wx/graphics.h>
#include <wx/splitter.h>
#include <wx/spinctrl.h>
#include <wx/stdpaths.h>
#include <wx/filename.h>
#include <memory>
#ifdef Success
  #undef Success
#endif
#ifdef None
  #undef None
#endif
#ifdef Status
  #undef Status
#endif
#ifdef Region
  #undef Region
#endif
#include <thorvg.h>
#include "mvt_tile.hpp"
#include "backend_cpp.hpp"

static fs::path detect_app_root() {
    wxFileName exe(wxStandardPaths::Get().GetExecutablePath());
    fs::path dir(u8_to_path(std::string(exe.GetPath().utf8_str())));
    if (fs::exists(dir / "data")) return dir;
    if (dir.has_parent_path() && fs::exists(dir.parent_path() / "data")) return dir.parent_path();
    return fs::current_path();
}

static std::string path_to_file_uri(const fs::path& p) {
    static const char* hex = "0123456789ABCDEF";
    std::string in = path_to_u8(p);
    std::string out = "file://";
    out.reserve(in.size() * 3 + 8);
    for (unsigned char c : in) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~' || c == '/' || c == ':') {
            out += (char)c;
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 0x0F];
        }
    }
    return out;
}

static std::string shell_quote(const std::string& s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '"' || c == '$' || c == '\\') { out += '\\'; }
        out += c;
    }
    out += '"';
    return out;
}

static void reveal_in_file_manager(const std::string& file_path) {
    fs::path p = u8_to_path(file_path);
    if (!fs::exists(p)) return;
#ifdef _WIN32
    wxExecute("explorer.exe /select,\"" + wxString::FromUTF8(path_to_u8(p)) + "\"");
#else
    std::string qfile = shell_quote(path_to_u8(p));
    std::string qdir = shell_quote(path_to_u8(p.parent_path()));
    std::string cmd = "(command -v nautilus >/dev/null 2>&1 && nautilus --select " + qfile +
                      " || xdg-open " + qdir + ") >/dev/null 2>&1 &";
    std::system(cmd.c_str());
#endif
}

static wxGLAttributes make_gl_attrs() {
    wxGLAttributes a;
    a.PlatformDefaults().RGBA().DoubleBuffer().Depth(0).Stencil(8).EndList();
    return a;
}

class ThorvgMapPanel : public wxPanel {
    LocalBackend& backend;
    double center_lat = 55.635, center_lon = 37.605;
    int zoom = 13;
    double zoom_f = 13.0, target_zoom = 13.0;
    double z_anchor_lat = 0.0, z_anchor_lon = 0.0;
    wxPoint z_anchor_pt;
    wxTimer anim_timer;
    int pin_size = 46;
    bool show_contours = false;
    bool show_pois = true;
    bool show_transit = true;
    bool dragging = false;
    wxPoint drag_start;
    double drag_lat = 0.0, drag_lon = 0.0;
    bool assign_mode = false;
    std::vector<int> assign_photo_ids;
    bool has_pin = false;
    double pin_lat = 0.0, pin_lon = 0.0;

    struct ScreenCluster { wxRect rect; std::vector<PhotoItem> items; };
    std::vector<ScreenCluster> screen_clusters;

    wxPanel* missing_bar = nullptr;
    wxStaticText* mb_label = nullptr;
    wxButton* mb_dl_btn = nullptr;
    wxButton* mb_alt_btn = nullptr;
    wxButton* zoom_in_btn = nullptr;
    wxButton* zoom_out_btn = nullptr;
    std::string miss_code, miss_name, miss_level;
    bool miss_busy = false;

    std::mutex cache_mtx;
    std::unordered_map<std::string, std::shared_ptr<const DecodedTile>> base_tiles, contour_tiles;
    std::unordered_map<std::string, wxBitmap> pin_bmp_cache;
    std::set<std::string> inflight;
    struct TileJob { int z, x, y; bool contours; };
    std::vector<TileJob> job_queue;
    std::condition_variable job_cv;
    std::atomic<bool> stop_workers{false};
    std::vector<std::thread> workers;
    std::vector<PhotoItem> visible_photos;
    std::vector<uint32_t> framebuffer;
    tvg::SwCanvas* sw_canvas = nullptr;
    tvg::GlCanvas* gl_canvas = nullptr;
    tvg::Canvas* canvas = nullptr;
    wxGLCanvas* gl_helper = nullptr;
    std::unique_ptr<wxGLContext> gl_ctx;
    bool gpu_active = false;
    GLuint tile_fbo = 0, tile_rbo = 0, tile_ds_rbo = 0;
    wxBitmap screen_buf;
    std::unordered_map<std::string, wxBitmap> tile_bmp_cache;

public:
    std::function<void(double, double, std::vector<int>)> on_map_click;
    std::function<void(const std::vector<PhotoItem>&)> on_cluster_click;
    std::function<void()> on_region_downloaded;
    std::function<void()> on_toggle_contours;

    ThorvgMapPanel(wxWindow* parent, LocalBackend& be)
        : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxFULL_REPAINT_ON_RESIZE), backend(be), anim_timer(this) {
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        if (wxGLCanvas::IsDisplaySupported(make_gl_attrs())) {
            gl_helper = new wxGLCanvas(this, make_gl_attrs(), wxID_ANY, wxPoint(0, 0), wxSize(1, 1));
            gl_ctx = std::make_unique<wxGLContext>(gl_helper);
        }
        sw_canvas = tvg::SwCanvas::gen(); canvas = sw_canvas;

        missing_bar = new wxPanel(this, wxID_ANY, wxPoint(16, 12), wxSize(520, 36), wxBORDER_SIMPLE);
        missing_bar->SetBackgroundColour(wxColour(255, 255, 255));
        auto* mbar = new wxBoxSizer(wxHORIZONTAL);
        mb_label = new wxStaticText(missing_bar, wxID_ANY, "");
        mb_dl_btn = new wxButton(missing_bar, wxID_ANY, wxString::FromUTF8("Скачать карту"));
        mb_alt_btn = new wxButton(missing_bar, wxID_ANY, wxString::FromUTF8("+ Высоты"));
        mbar->Add(mb_label, 1, wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, 8);
        mbar->Add(mb_dl_btn, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
        mbar->Add(mb_alt_btn, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
        missing_bar->SetSizer(mbar); missing_bar->Hide();

        zoom_in_btn = new wxButton(this, wxID_ANY, "+", wxPoint(0, 0), wxSize(40, 32), wxBU_EXACTFIT);
        zoom_out_btn = new wxButton(this, wxID_ANY, "-", wxPoint(0, 0), wxSize(40, 32), wxBU_EXACTFIT);
        zoom_in_btn->SetFont(wxFontInfo(12).Bold());
        zoom_out_btn->SetFont(wxFontInfo(12).Bold());
        zoom_in_btn->SetToolTip(wxString::FromUTF8("Приблизить (+)"));
        zoom_out_btn->SetToolTip(wxString::FromUTF8("Отдалить (-)"));
        zoom_in_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { ZoomBy(1.0); });
        zoom_out_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { ZoomBy(-1.0); });
        Bind(wxEVT_SIZE, [this](wxSizeEvent& e) {
            e.Skip();
            wxSize sz = GetClientSize();
            zoom_in_btn->SetPosition(wxPoint(sz.x - 46, 12));
            zoom_out_btn->SetPosition(wxPoint(sz.x - 46, 46));
            zoom_in_btn->Raise(); zoom_out_btn->Raise();
        });
        CallAfter([this]() {
            wxSize sz = GetClientSize();
            zoom_in_btn->SetPosition(wxPoint(sz.x - 46, 12));
            zoom_out_btn->SetPosition(wxPoint(sz.x - 46, 46));
            zoom_in_btn->Raise(); zoom_out_btn->Raise();
        });

        mb_dl_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            if (miss_busy || miss_code.empty()) return;
            miss_busy = true; mb_dl_btn->Disable(); mb_alt_btn->Disable();
            std::string code = miss_code, name = miss_name, lvl = miss_level;
            std::thread([this, code, name, lvl]() {
                backend.download_region(code, name, lvl, 14);
                wxTheApp->CallAfter([this]() { miss_busy = false; ClearTileCache(); CheckCenterRegion(); if (on_region_downloaded) on_region_downloaded(); });
            }).detach();
        });
        mb_alt_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            if (miss_busy || miss_code.empty()) return;
            miss_busy = true; mb_dl_btn->Disable(); mb_alt_btn->Disable();
            std::string code = miss_code; int step = (code.rfind("admin_0_", 0) == 0) ? 20 : 10;
            std::thread([this, code, step]() {
                backend.build_region_contours(code, step, 14);
                wxTheApp->CallAfter([this]() { miss_busy = false; ClearTileCache(); CheckCenterRegion(); if (on_region_downloaded) on_region_downloaded(); });
            }).detach();
        });
        Bind(wxEVT_PAINT, &ThorvgMapPanel::OnPaint, this);
        Bind(wxEVT_MOUSEWHEEL, &ThorvgMapPanel::OnWheel, this);
        Bind(wxEVT_LEFT_DOWN, &ThorvgMapPanel::OnMouseDown, this);
        Bind(wxEVT_MIDDLE_DOWN, [this](wxMouseEvent&) { if (on_toggle_contours) on_toggle_contours(); });
        Bind(wxEVT_LEFT_UP, &ThorvgMapPanel::OnMouseUp, this);
        Bind(wxEVT_MOTION, &ThorvgMapPanel::OnMouseMove, this);
        Bind(wxEVT_TIMER, [this](wxTimerEvent&) {
            double diff = target_zoom - zoom_f;
            if (std::fabs(diff) < 0.008) {
                zoom_f = target_zoom; zoom = int(std::round(zoom_f));
                anim_timer.Stop(); Refresh(false); CheckCenterRegion(); return;
            }
            zoom_f += diff * 0.34;
            zoom = std::clamp(int(std::floor(zoom_f + 0.001)), 4, 18);
            wxSize sz = GetClientSize();
            double scale = std::pow(2.0, zoom_f - zoom);
            double tpx = 256.0 * scale;
            double dx = (z_anchor_pt.x - sz.x / 2.0) / tpx, dy = (z_anchor_pt.y - sz.y / 2.0) / tpx;
            center_lon = tile_x_to_lon(lon_to_tile_x(z_anchor_lon, zoom) - dx, zoom);
            center_lat = tile_y_to_lat(lat_to_tile_y(z_anchor_lat, zoom) - dy, zoom);
            Refresh(false);
        }, anim_timer.GetId());
        for (int w = 0; w < 4; ++w) {
            workers.emplace_back([this]() {
                while (!stop_workers.load()) {
                    TileJob job{};
                    {
                        std::unique_lock<std::mutex> lk(cache_mtx);
                        job_cv.wait(lk, [this]() { return stop_workers.load() || !job_queue.empty(); });
                        if (stop_workers.load()) return;
                        job = job_queue.back();
                        job_queue.pop_back();
                    }
                    std::string key = (job.contours ? "c:" : "b:") + std::to_string(job.z) + "/" + std::to_string(job.x) + "/" + std::to_string(job.y);
                    std::string raw = job.contours ? backend.get_contour_tile(job.z, job.x, job.y) : backend.get_base_tile(job.z, job.x, job.y);
                    auto dt = std::make_shared<DecodedTile>(raw.empty() ? DecodedTile{} : decode_mvt(raw));
                    {
                        std::lock_guard<std::mutex> lk(cache_mtx);
                        if (job.contours) contour_tiles[key] = dt;
                        else base_tiles[key] = dt;
                        inflight.erase(key);
                    }
                    wxTheApp->CallAfter([this]() { Refresh(false); });
                }
            });
        }
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 32; ++x) ensure_tile_async(4, x, y, false);
        for (int y = 6; y < 16; ++y) for (int x = 16; x < 30; ++x) ensure_tile_async(5, x, y, false);
    }
    ~ThorvgMapPanel() override {
        stop_workers.store(true); job_cv.notify_all();
        for (auto& t : workers) if (t.joinable()) t.join();
    }

    void SetContours(bool on) { show_contours = on; tile_bmp_cache.clear(); Refresh(false); }
    void SetPois(bool on) { show_pois = on; Refresh(false); }
    void SetTransit(bool on) { show_transit = on; Refresh(false); }
    void CenterOn(double lat, double lon, int z = 14) { anim_timer.Stop(); center_lat = lat; center_lon = lon; zoom = std::clamp(z, 4, 18); zoom_f = target_zoom = double(zoom); Refresh(false); CheckCenterRegion(); }
    void ZoomBy(double step) {
        wxSize sz = GetClientSize();
        ZoomAt(step, wxPoint(sz.x / 2, sz.y / 2));
    }
    void ChangePinSize(int delta) { pin_size = std::clamp(pin_size + delta, 32, 96); pin_bmp_cache.clear(); Refresh(false); }
    void ClearPinCache() { pin_bmp_cache.clear(); Refresh(false); }
    void PanByPixels(double dx, double dy) {
        anim_timer.Stop();
        double tpx = 256.0 * std::pow(2.0, zoom_f - zoom);
        center_lon = tile_x_to_lon(lon_to_tile_x(center_lon, zoom) + dx / tpx, zoom);
        center_lat = tile_y_to_lat(lat_to_tile_y(center_lat, zoom) + dy / tpx, zoom);
        Refresh(false);
        CheckCenterRegion();
    }
    void SetPhotos(std::vector<PhotoItem> pts) { visible_photos = std::move(pts); Refresh(false); }
    void StartAssign(std::vector<int> pids) { assign_mode = true; assign_photo_ids = std::move(pids); SetCursor(wxCursor(wxCURSOR_CROSS)); }
    void ClearTileCache() { std::lock_guard<std::mutex> lk(cache_mtx); base_tiles.clear(); contour_tiles.clear(); tile_bmp_cache.clear(); Refresh(false); }

    void CheckCenterRegion() {
        if (miss_busy || zoom < 7) { if (zoom < 7) missing_bar->Hide(); return; }
        double lat = center_lat, lon = center_lon;
        std::thread([this, lat, lon]() {
            auto reg = backend.lookup_region(lat, lon, "admin_1");
            wxTheApp->CallAfter([this, reg]() {
                if (miss_busy) return;
                if (!reg.found || (reg.downloaded && reg.contours_downloaded)) { missing_bar->Hide(); return; }
                miss_code = reg.code; miss_name = reg.name; miss_level = reg.level;
                mb_dl_btn->Enable(!reg.downloaded); mb_alt_btn->Enable(!reg.contours_downloaded);
                mb_label->SetLabel(wxString::FromUTF8(reg.downloaded ? ("Нет высот: " + reg.name) : ("Нет карты: " + reg.name)));
                missing_bar->Layout(); missing_bar->Show();
            });
        }).detach();
    }

private:
    static double lon_to_tile_x(double lon, int z) { return (lon + 180.0) / 360.0 * (1 << z); }
    static double lat_to_tile_y(double lat, int z) {
        double rad = std::clamp(lat, -85.0511, 85.0511) * M_PI / 180.0;
        return (1.0 - std::log(std::tan(rad) + 1.0 / std::cos(rad)) / M_PI) / 2.0 * (1 << z);
    }
    static double tile_x_to_lon(double tx, int z) { return tx / (1 << z) * 360.0 - 180.0; }
    static double tile_y_to_lat(double ty, int z) {
        double n = M_PI - 2.0 * M_PI * ty / (1 << z);
        return 180.0 / M_PI * std::atan(0.5 * (std::exp(n) - std::exp(-n)));
    }
    void ensure_tile_async(int z, int x, int y, bool contours) {
        std::string key = (contours ? "c:" : "b:") + std::to_string(z) + "/" + std::to_string(x) + "/" + std::to_string(y);
        {
            std::lock_guard<std::mutex> lk(cache_mtx);
            if ((contours ? contour_tiles.count(key) : base_tiles.count(key)) || inflight.count(key)) return;
            inflight.insert(key);
            if (job_queue.size() > 160) {
                auto old = job_queue.front();
                inflight.erase((old.contours ? "c:" : "b:") + std::to_string(old.z) + "/" + std::to_string(old.x) + "/" + std::to_string(old.y));
                job_queue.erase(job_queue.begin());
            }
            job_queue.push_back({z, x, y, contours});
        }
        job_cv.notify_one();
    }
    static bool is_green(const std::string_view k, const std::string_view kd) {
        static const std::set<std::string_view> g = {"forest","wood","park","garden","grass","meadow","scrub","heath","nature_reserve","national_park","recreation_ground","village_green","orchard","farmland"};
        return g.count(k) > 0 || g.count(kd) > 0;
    }
    static bool is_path(const std::string_view k, const std::string_view kd) {
        static const std::set<std::string_view> p = {"path","footway","cycleway","track","steps","pedestrian"};
        return p.count(k) > 0 || p.count(kd) > 0;
    }
    void draw_tile_to_canvas(const DecodedTile& dt, double ox, double oy, double tile_px, bool is_contour, int vw, int vh, bool is_overzoom = false, int pass_order = -1) {
        if (!is_contour) { double pad = (zoom <= 6) ? 1.6 : 0.45; ox -= pad; oy -= pad; tile_px += pad * 2.0; }
        double sc = tile_px / double(dt.extent ? dt.extent : 4096);
        auto in_view = [&](const std::vector<std::pair<float, float>>& pts) -> bool {
            float minx = 1e9f, miny = 1e9f, maxx = -1e9f, maxy = -1e9f;
            for (const auto& pt : pts) {
                float sx = float(ox + pt.first * sc), sy = float(oy + pt.second * sc);
                if (sx < minx) minx = sx; if (sy < miny) miny = sy;
                if (sx > maxx) maxx = sx; if (sy > maxy) maxy = sy;
            }
            return !(maxx < -16.0f || maxy < -16.0f || minx > vw + 16.0f || miny > vh + 16.0f);
        };
        if (!is_contour) {
            bool has_earth = false;
            for (const auto& poly : dt.polys) if (poly.order == 0) { has_earth = true; break; }
            bool has_land_feat = false;
            for (const auto& l : dt.lines) if (l.layer == "roads") { has_land_feat = true; break; }
            for (const auto& pl : dt.polys) if (pl.order == 1 || pl.order == 3) { has_land_feat = true; break; }
            if (!has_earth && !is_overzoom && zoom >= 8 && has_land_feat) {
                auto esh = tvg::Shape::gen();
                float x0 = float(std::floor(ox)), y0 = float(std::floor(oy));
                float x1 = float(std::ceil(ox + tile_px)), y1 = float(std::ceil(oy + tile_px));
                esh->appendRect(x0, y0, x1 - x0, y1 - y0);
                esh->fill(242, 239, 233, 255);
                canvas->add(esh);
            }
            tvg::Shape* merged_bld = nullptr;
            for (const auto& poly : dt.polys) {
                if (pass_order >= 0 && poly.order != pass_order) continue;
                                bool is_bld = (poly.order == 3);
                if (is_bld && zoom < 14) continue;
                uint8_t r = 242, g = 239, b = 233;
                if (poly.order == 2) { r = 158; g = 199; b = 230; }
                else if (poly.order == 1) {
                    if (is_green(poly.kind, poly.kind_detail)) { r = 191; g = 226; b = 173; }
                    else if (poly.layer == "natural") continue;
                    else { r = 232; g = 228; b = 222; }
                } else if (is_bld) { r = 208; g = 197; b = 181; }
                if (is_bld && !merged_bld) {
                    merged_bld = tvg::Shape::gen(); merged_bld->fill(208, 197, 181, 255);
                    merged_bld->strokeWidth(0.8f); merged_bld->strokeFill(165, 152, 136, 255);
                }
                auto sh = is_bld ? merged_bld : tvg::Shape::gen();
                bool any_ring = false;
                for (size_t ri = 0; ri < poly.rings.size(); ++ri) {
                    const auto& ring = poly.rings[ri];
                    if (ring.size() < 3 || (ri == 0 && !in_view(ring))) continue;
                    float lx = float(ox + ring[0].first * sc), ly = float(oy + ring[0].second * sc);
                    sh->moveTo(lx, ly); size_t kept = 1;
                    for (size_t i = 1; i < ring.size(); ++i) {
                        float nx = float(ox + ring[i].first * sc), ny = float(oy + ring[i].second * sc);
                        if (poly.order != 0 && zoom > 6 && !is_overzoom && std::fabs(nx - lx) + std::fabs(ny - ly) < 1.2f) continue;
                        sh->lineTo(nx, ny); lx = nx; ly = ny; ++kept;
                    }
                    if (kept >= 3) { sh->close(); any_ring = true; }
                }
                if (!is_bld && any_ring) { sh->fillRule(tvg::FillRule::EvenOdd); sh->fill(r, g, b, 255); canvas->add(sh); }
            }
            if (merged_bld) canvas->add(merged_bld);
        }
        if (pass_order >= 0 && pass_order != 4) return;
        for (const auto& line : dt.lines) {
            if (!is_contour && line.layer != "roads" && line.layer != "boundaries" && line.layer != "transit") continue;
            const bool is_rail = line.layer == "transit" && (line.kind == "rail" || line.kind_detail == "rail");
            const bool is_metro = line.layer == "transit" && !is_rail;
            auto sh = tvg::Shape::gen(); bool any = false;
            float ext_f = float(dt.extent ? dt.extent : 4096);
            for (const auto& path : line.paths) {
                if (path.size() < 2 || !in_view(path)) continue;
                if (line.layer == "boundaries") {
                    bool on_edge = true;
                    for (const auto& pt : path) if (pt.first > 8.0f && pt.first < ext_f - 8.0f && pt.second > 8.0f && pt.second < ext_f - 8.0f) { on_edge = false; break; }
                    if (on_edge) continue;
                }
                float lx = float(ox + path[0].first * sc), ly = float(oy + path[0].second * sc);
                sh->moveTo(lx, ly);
                for (size_t i = 1; i < path.size(); ++i) {
                    float nx = float(ox + path[i].first * sc), ny = float(oy + path[i].second * sc);
                    if (!is_overzoom && i + 1 < path.size() && std::fabs(nx - lx) + std::fabs(ny - ly) < 1.2f) continue;
                    sh->lineTo(nx, ny); lx = nx; ly = ny;
                }
                any = true;
            }
            if (!any) continue;
            if (is_rail) {
                if (zoom < 9) continue;
                sh->strokeWidth(3.0f); sh->strokeFill(138, 138, 144, 235);
                canvas->add(sh);
                auto sh2 = tvg::Shape::gen();
                for (const auto& path : line.paths) {
                    if (path.size() < 2 || !in_view(path)) continue;
                    float lx = float(ox + path[0].first * sc), ly = float(oy + path[0].second * sc);
                    sh2->moveTo(lx, ly);
                    for (size_t i = 1; i < path.size(); ++i) {
                        float nx = float(ox + path[i].first * sc), ny = float(oy + path[i].second * sc);
                        if (!is_overzoom && i + 1 < path.size() && std::fabs(nx - lx) + std::fabs(ny - ly) < 1.2f) continue;
                        sh2->lineTo(nx, ny); lx = nx; ly = ny;
                    }
                }
                float d[2] = {2.0f, 7.0f};
                sh2->strokeDash(d, 2); sh2->strokeWidth(2.6f); sh2->strokeFill(255, 255, 255, 255);
                canvas->add(sh2);
                continue;
            }
            if (is_metro) {
                if (zoom < 11) continue;
                float d[2] = {5.0f, 4.0f};
                sh->strokeDash(d, 2);
                sh->strokeWidth(1.6f);
                sh->strokeFill(line.kind == "ferry" ? 95 : (line.kind == "tram" ? 120 : 70), line.kind == "ferry" ? 140 : (line.kind == "tram" ? 95 : 130), line.kind == "ferry" ? 170 : 180, 210);
                canvas->add(sh);
                continue;
            }
            if (is_contour) {
                if (zoom < 11) continue;
                if (zoom < 13) { sh->strokeWidth(0.75f); sh->strokeFill(145, 98, 52, 95); }
                else { sh->strokeWidth(1.0f); sh->strokeFill(140, 88, 40, 175); }
            }
            else if (line.layer == "boundaries") { float d[2] = {4.0f, 3.0f}; sh->strokeDash(d, 2); sh->strokeWidth(1.2f); sh->strokeFill(140, 130, 155, 220); }
            else if (is_path(line.kind, line.kind_detail)) { if (zoom < 11) continue; float d[2] = {3.0f, 2.5f}; sh->strokeDash(d, 2); sh->strokeWidth(1.2f); sh->strokeFill(122, 106, 88, 230); }
            else if (line.kind == "highway") { sh->strokeWidth(zoom >= 13 ? 5.0f : 2.2f); sh->strokeFill(255, 209, 138, 255); }
            else if (line.kind == "major_road" || line.kind == "medium_road") { sh->strokeWidth(zoom >= 13 ? 3.8f : 1.6f); sh->strokeFill(255, 242, 198, 255); }
            else if (line.kind == "minor_road" || line.kind == "residential" || line.kind == "service" || line.kind == "unclassified" || line.kind == "living_street") {
                if (zoom < 12) continue;
                sh->strokeWidth(zoom >= 14 ? 2.4f : 1.1f); sh->strokeFill(255, 255, 255, 255);
            } else continue;
            canvas->add(sh);
        }
    }
    wxBitmap render_tile_256(const DecodedTile& bdt, double sub_ox, double sub_oy, double sub_tpx, bool overz, const DecodedTile* cdt, double c_ox = 0.0, double c_oy = 0.0, double c_tpx = 256.0) {
        const int S = 256;
        using GenFBProc = void (*)(GLsizei, GLuint*);
        using BindFBProc = void (*)(GLenum, GLuint);
        using GenRBProc = void (*)(GLsizei, GLuint*);
        using BindRBProc = void (*)(GLenum, GLuint);
        using RBStorageProc = void (*)(GLenum, GLenum, GLsizei, GLsizei);
        using FBRenderbufferProc = void (*)(GLenum, GLenum, GLenum, GLuint);
        using CheckFBProc = GLenum (*)(GLenum);
        using GetErrorProc = GLenum (*)(void);
        using ViewportProc = void (*)(GLint, GLint, GLsizei, GLsizei);
        using BufferProc = void (*)(GLenum);
        using ReadPixelsProc = void (*)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void*);
        using ClearColorProc = void (*)(GLfloat, GLfloat, GLfloat, GLfloat);
        using ClearProc = void (*)(GLbitfield);
        using DeleteFBProc = void (*)(GLsizei, const GLuint*);
        using DeleteRBProc = void (*)(GLsizei, const GLuint*);

        bool using_gl = false;
        ReadPixelsProc pReadPix = nullptr;
        GetErrorProc pGetError = nullptr;
        static std::once_flag gl_diag_once;
        auto gl_diag = [&](const std::string& msg) {
            std::call_once(gl_diag_once, [&]() {
                if (using_gl)
                    std::cerr << "[GPU] GlCanvas + tile_fbo запущен (FBO=" << tile_fbo << ")" << std::endl;
                else
                    std::cerr << "[GPU] откат в SwCanvas: " << msg << std::endl;
            });
        };
        std::string gl_reason;
        if (gl_helper && gl_ctx && gl_ctx->IsOK() && gl_helper->SetCurrent(*gl_ctx)) {
            void *disp = nullptr, *surf = nullptr, *ctx = nullptr;
            auto load_gl_proc = [](const char* name) -> void* {
#ifdef _WIN32
                // wglGetProcAddress при ошибке может вернуть 1, 2, 3 или -1 —
                // такие значения считаем неудачей и делаем fallback на opengl32.dll
                if (void* p = (void*)wglGetProcAddress(name)) {
                    if (p != (void*)1 && p != (void*)2 && p != (void*)3 && p != (void*)-1) return p;
                }
                return (void*)GetProcAddress(GetModuleHandleA("opengl32.dll"), name);
#else
                if (void* p = (void*)glXGetProcAddressARB(reinterpret_cast<const GLubyte*>(name))) return p;
                return (void*)eglGetProcAddress(name);
#endif
            };
#ifdef _WIN32
            // thorvg.h: для WGL surface — это HDC, display — nullptr
            // (движок считает текущий GL-контекст уже привязанным).
            disp = nullptr;
            surf = (void*)wglGetCurrentDC();
            ctx = (void*)wglGetCurrentContext();
#else
            // ThorVG 1.0: для GLX display/surface должны быть nullptr
            // (движок считает текущий GL-контекст уже привязанным), валиден только context.
            ctx = (void*)glXGetCurrentContext();
            disp = nullptr;
            surf = nullptr;
#endif
            GenFBProc pGenFB = nullptr;
            BindFBProc pBindFB = nullptr;
            GenRBProc pGenRB = nullptr;
            BindRBProc pBindRB = nullptr;
            RBStorageProc pRBStor = nullptr;
            FBRenderbufferProc pFBRB = nullptr;
            CheckFBProc pCheckFB = nullptr;
            ViewportProc pViewport = nullptr;
            BufferProc pDrawBuffer = nullptr;
            ClearColorProc pClearColor = nullptr;
            ClearProc pClear = nullptr;
            DeleteFBProc pDeleteFB = nullptr;
            DeleteRBProc pDeleteRB = nullptr;
            if (ctx) {
                pGenFB = (GenFBProc)load_gl_proc("glGenFramebuffers");
                pBindFB = (BindFBProc)load_gl_proc("glBindFramebuffer");
                pGenRB = (GenRBProc)load_gl_proc("glGenRenderbuffers");
                pBindRB = (BindRBProc)load_gl_proc("glBindRenderbuffer");
                pRBStor = (RBStorageProc)load_gl_proc("glRenderbufferStorage");
                pFBRB = (FBRenderbufferProc)load_gl_proc("glFramebufferRenderbuffer");
                pCheckFB = (CheckFBProc)load_gl_proc("glCheckFramebufferStatus");
                pViewport = (ViewportProc)load_gl_proc("glViewport");
                pDrawBuffer = (BufferProc)load_gl_proc("glDrawBuffer");
                pReadPix = (ReadPixelsProc)load_gl_proc("glReadPixels");
                pGetError = (GetErrorProc)load_gl_proc("glGetError");
                pClearColor = (ClearColorProc)load_gl_proc("glClearColor");
                pClear = (ClearProc)load_gl_proc("glClear");
                pDeleteFB = (DeleteFBProc)load_gl_proc("glDeleteFramebuffers");
                pDeleteRB = (DeleteRBProc)load_gl_proc("glDeleteRenderbuffers");

                if (!tile_fbo && pGenFB && pBindFB && pGenRB && pBindRB && pRBStor && pFBRB && pCheckFB) {
                    GLuint new_fbo = 0, new_color = 0, new_depth_stencil = 0;
                    pGenFB(1, &new_fbo); pBindFB(GL_FRAMEBUFFER, new_fbo);
                    pGenRB(1, &new_color); pBindRB(GL_RENDERBUFFER, new_color);
                    pRBStor(GL_RENDERBUFFER, GL_RGBA8, S, S); pFBRB(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, new_color);
                    pGenRB(1, &new_depth_stencil); pBindRB(GL_RENDERBUFFER, new_depth_stencil);
                    pRBStor(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, S, S); pFBRB(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, new_depth_stencil);
                    const GLenum status = pCheckFB(GL_FRAMEBUFFER);
                    pBindFB(GL_FRAMEBUFFER, 0);
                    if (status == GL_FRAMEBUFFER_COMPLETE) {
                        tile_fbo = new_fbo; tile_rbo = new_color; tile_ds_rbo = new_depth_stencil;
                    } else {
                        std::cerr << "[GL FBO ERR] неполный framebuffer, status=0x" << std::hex << status << std::dec << std::endl;
                        gl_reason = "framebuffer неполный (status!=GL_FRAMEBUFFER_COMPLETE)";
                        if (pDeleteFB) pDeleteFB(1, &new_fbo);
                        if (pDeleteRB) { pDeleteRB(1, &new_color); pDeleteRB(1, &new_depth_stencil); }
                    }
                }
                if (tile_fbo) {
                    if (!gl_canvas) gl_canvas = tvg::GlCanvas::gen();
                    if (!gl_canvas) gl_reason = "GlCanvas::gen() вернул nullptr";
                    else if (!(pViewport && pDrawBuffer && pClearColor && pClear)) gl_reason = "не загружены gl-функции (viewport/draw/clear)";
                    if (gl_canvas && pViewport && pDrawBuffer && pClearColor && pClear &&
                        gl_canvas->target(disp, surf, ctx, int32_t(tile_fbo), S, S, tvg::ColorSpace::ABGR8888S) == tvg::Result::Success) {
                        pBindFB(GL_FRAMEBUFFER, tile_fbo);
                        pViewport(0, 0, S, S);
                        pDrawBuffer(GL_COLOR_ATTACHMENT0);
                        pClearColor(0.0f, 0.0f, 0.0f, 1.0f);
                        pClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
                        pBindFB(GL_FRAMEBUFFER, 0);
                        using_gl = true; canvas = gl_canvas;
                        if (!gpu_active) {
                            gpu_active = true;
                            if (auto* top = wxDynamicCast(wxGetTopLevelParent(this), wxTopLevelWindow))
                                top->SetTitle(wxString::FromUTF8("Фотокарта (C++ / wxWidgets + ThorVG [GPU FBO])"));
                        }
                    } else if (gl_reason.empty()) gl_reason = "GlCanvas->target(FBO) вернул ошибку";
                }
            } else gl_reason = "нет текущего GL-контекста после SetCurrent()";
        }
        if (gl_reason.empty() && !using_gl) {
            if (!gl_helper) gl_reason = "wxGLCanvas не создан (GL не поддерживается дисплеем)";
            else if (!gl_ctx || !gl_ctx->IsOK()) gl_reason = "wxGLContext не создан или не валиден";
            else gl_reason = "SetCurrent() не удался (виджет не realized / нет X11 drawable)";
        }
        gl_diag(gl_reason);
        bool bdt_land = false;
        for (const auto& l : bdt.lines) if (l.layer == "roads") { bdt_land = true; break; }
        for (const auto& pl : bdt.polys) if (pl.order == 0 || pl.order == 1 || pl.order == 3) { bdt_land = true; break; }
        bool ocean_bg = (zoom <= 5) || overz || !bdt_land;
        if (!using_gl) {
            canvas = sw_canvas;
            framebuffer.assign(size_t(S) * S, ocean_bg ? 0xFF9EC7E6 : 0xFFF2EFE9);
            sw_canvas->target(framebuffer.data(), S, S, S, tvg::ColorSpace::ARGB8888);
        }
        canvas->remove();
        auto bg = tvg::Shape::gen(); bg->appendRect(0, 0, float(S), float(S));
        if (ocean_bg) bg->fill(158, 199, 230, 255); else bg->fill(242, 239, 233, 255);
        canvas->add(bg);
        draw_tile_to_canvas(bdt, sub_ox, sub_oy, sub_tpx, false, S, S, overz, -1);
        if (cdt) draw_tile_to_canvas(*cdt, c_ox, c_oy, c_tpx, true, S, S, c_tpx > 256.5, -1);
        canvas->draw(true); canvas->sync();

        wxBitmap bmp(S, S, 32);
        bmp.UseAlpha(true);
        wxAlphaPixelData data(bmp);
        bool gl_ok = false;
        if (data) {
            if (using_gl) {
#ifdef _WIN32
                auto pBindFB2 = (BindFBProc)wglGetProcAddress("glBindFramebuffer");
                auto pReadBuf = (BufferProc)GetProcAddress(GetModuleHandleA("opengl32.dll"), "glReadBuffer");
#else
                auto pBindFB2 = (BindFBProc)glXGetProcAddressARB(reinterpret_cast<const GLubyte*>("glBindFramebuffer"));
                auto pReadBuf = (BufferProc)glXGetProcAddressARB(reinterpret_cast<const GLubyte*>("glReadBuffer"));
                if (!pBindFB2) pBindFB2 = (BindFBProc)eglGetProcAddress("glBindFramebuffer");
                if (!pReadBuf) pReadBuf = (BufferProc)eglGetProcAddress("glReadBuffer");
#endif
                if (pBindFB2 && pReadBuf && pReadPix && pGetError) {
                    pBindFB2(GL_FRAMEBUFFER, tile_fbo);
                    pReadBuf(GL_COLOR_ATTACHMENT0);
                    std::vector<uint8_t> rgba(size_t(S) * S * 4);
                    pReadPix(0, 0, S, S, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
                    const GLenum gl_err = pGetError();
                    pBindFB2(GL_FRAMEBUFFER, 0);
                    if (gl_err == GL_NO_ERROR) {
                        gl_ok = true;
                        wxAlphaPixelData::Iterator p(data);
                        for (int y = 0; y < S; ++y) {
                            auto row = p; const uint8_t* src = rgba.data() + size_t(S - 1 - y) * S * 4;
                            for (int x = 0; x < S; ++x, ++row, src += 4) { row.Alpha() = src[3]; row.Red() = src[0]; row.Green() = src[1]; row.Blue() = src[2]; }
                            p.OffsetY(data, 1);
                        }
                    } else {
                        std::cerr << "[GL READ ERR] glReadPixels вернул ошибку 0x" << std::hex << gl_err << std::dec << std::endl;
                    }
                }
            }
            if (!gl_ok) {
                framebuffer.assign(size_t(S) * S, ocean_bg ? 0xFF9EC7E6 : 0xFFF2EFE9);
                sw_canvas->target(framebuffer.data(), S, S, S, tvg::ColorSpace::ARGB8888);
                sw_canvas->remove();
                auto bg2 = tvg::Shape::gen(); bg2->appendRect(0, 0, float(S), float(S));
                if (ocean_bg) bg2->fill(158, 199, 230, 255); else bg2->fill(242, 239, 233, 255);
                sw_canvas->add(bg2);
                canvas = sw_canvas;
                draw_tile_to_canvas(bdt, sub_ox, sub_oy, sub_tpx, false, S, S, overz, -1);
                if (cdt) draw_tile_to_canvas(*cdt, c_ox, c_oy, c_tpx, true, S, S, c_tpx > 256.5, -1);
                sw_canvas->draw(true); sw_canvas->sync();
                wxAlphaPixelData::Iterator p(data);
                for (int y = 0; y < S; ++y) {
                    auto row = p;
                    for (int x = 0; x < S; ++x, ++row) { uint32_t px = framebuffer[y * S + x]; row.Alpha() = 0xFF; row.Red() = (px >> 16) & 0xFF; row.Green() = (px >> 8) & 0xFF; row.Blue() = px & 0xFF; }
                    p.OffsetY(data, 1);
                }
            }
        }
        return bmp;
    }
    void draw_screen_tile(wxDC& dc, wxGraphicsContext* gc, int wx_t, int ty, int ox, int oy, int dst_w, int dst_h, int req_z, int rdz, int& rendered_this_frame, bool& need_more_frames) {
        auto draw_bitmap = [&](const wxBitmap& bmp) {
            if (dst_w == 256 && dst_h == 256) dc.DrawBitmap(bmp, ox, oy, false);
            else { wxMemoryDC sdc(const_cast<wxBitmap&>(bmp)); dc.StretchBlit(ox, oy, dst_w, dst_h, &sdc, 0, 0, 256, 256); }
        };
        std::shared_ptr<const DecodedTile> found_bdt, found_cdt;
        std::string bmp_key;
        wxBitmap cached_bmp;
        int found_pz = -1;
        bool has_c = false;
        {
            std::lock_guard<std::mutex> lk(cache_mtx);
            for (int pz = req_z; pz >= 4; --pz) {
                int dz = zoom - pz;
                auto pit = base_tiles.find("b:" + std::to_string(pz) + "/" + std::to_string(wx_t >> dz) + "/" + std::to_string(ty >> dz));
                if (pit != base_tiles.end() && pit->second && !pit->second->polys.empty()) { found_pz = pz; found_bdt = pit->second; break; }
            }
            if (found_bdt && show_contours && zoom >= 9) {
                int cz = std::min(zoom, 14), cdz = zoom - cz;
                auto cit = contour_tiles.find("c:" + std::to_string(cz) + "/" + std::to_string(wx_t >> cdz) + "/" + std::to_string(ty >> cdz));
                if (cit != contour_tiles.end() && cit->second && !cit->second->lines.empty()) { found_cdt = cit->second; has_c = true; }
            }
            if (found_bdt) {
                bmp_key = std::to_string(zoom) + "/" + std::to_string(wx_t) + "/" + std::to_string(ty) + "_p" + std::to_string(found_pz) + (has_c ? "_c1" : "_c0");
                auto bit = tile_bmp_cache.find(bmp_key);
                if (bit != tile_bmp_cache.end() && bit->second.IsOk()) cached_bmp = bit->second;
            }
        }
        if (found_bdt) {
            if (cached_bmp.IsOk()) { draw_bitmap(cached_bmp); return; }
            if (rendered_this_frame < 16) {
                ++rendered_this_frame;
                int dz = zoom - found_pz;
                int sub_x = wx_t & ((1 << dz) - 1), sub_y = ty & ((1 << dz) - 1);
                int cz = std::min(zoom, 14), cdz = zoom - cz;
                int sub_cx = wx_t & ((1 << cdz) - 1), sub_cy = ty & ((1 << cdz) - 1);
                wxBitmap tbmp = render_tile_256(*found_bdt, -sub_x * 256.0, -sub_y * 256.0, 256.0 * (1 << dz), found_pz < req_z, found_cdt.get(), -sub_cx * 256.0, -sub_cy * 256.0, 256.0 * (1 << cdz));
                {
                    std::lock_guard<std::mutex> lk(cache_mtx);
                    cached_bmp = tile_bmp_cache.emplace(bmp_key, std::move(tbmp)).first->second;
                }
                if (cached_bmp.IsOk()) draw_bitmap(cached_bmp);
                return;
            }
            need_more_frames = true;
            return;
        }
        std::lock_guard<std::mutex> lk(cache_mtx);
        for (int az = zoom - 1; az >= 4; --az) {
            int dz = zoom - az;
            std::string prefix = std::to_string(az) + "/" + std::to_string(wx_t >> dz) + "/" + std::to_string(ty >> dz) + "_";
            for (const auto& kv : tile_bmp_cache) {
                if (kv.first.compare(0, prefix.size(), prefix) == 0 && kv.second.IsOk()) {
                    int sub_w = std::max(1, 256 >> dz);
                    wxMemoryDC src_dc(const_cast<wxBitmap&>(kv.second));
                    dc.StretchBlit(ox, oy, dst_w, dst_h, &src_dc, (wx_t & ((1 << dz) - 1)) * sub_w, (ty & ((1 << dz) - 1)) * sub_w, sub_w, sub_w);
                    return;
                }
            }
        }
    }
    void OnPaint(wxPaintEvent&) {
        wxSize sz = GetClientSize();
        if (sz.x <= 0 || sz.y <= 0) return;
        if (!screen_buf.IsOk() || screen_buf.GetWidth() != sz.x || screen_buf.GetHeight() != sz.y) screen_buf.Create(sz.x, sz.y);
        wxBufferedPaintDC dc(this, screen_buf);
        dc.SetBrush(wxBrush(zoom <= 5 ? wxColour(158, 199, 230) : wxColour(242, 239, 233)));
        dc.SetPen(*wxTRANSPARENT_PEN); dc.DrawRectangle(0, 0, sz.x, sz.y);

        const double tile_px = 256.0 * std::pow(2.0, zoom_f - zoom);
        double cx = lon_to_tile_x(center_lon, zoom), cy = lat_to_tile_y(center_lat, zoom);
        int max_t = 1 << zoom;
        int x0 = int(std::floor(cx - (sz.x / 2.0) / tile_px)), x1 = int(std::floor(cx + (sz.x / 2.0) / tile_px));
        int y0 = std::max(0, int(std::floor(cy - (sz.y / 2.0) / tile_px))), y1 = std::min(max_t - 1, int(std::floor(cy + (sz.y / 2.0) / tile_px)));
        int req_z = std::min(zoom, 14), rdz = zoom - req_z;

        for (int ty = std::max(0, y0 - 2); ty <= std::min(max_t - 1, y1 + 2); ++ty) {
            for (int tx = x0 - 2; tx <= x1 + 2; ++tx) {
                int wx_t = ((tx % max_t) + max_t) % max_t;
                ensure_tile_async(req_z, wx_t >> rdz, ty >> rdz, false);
                if (req_z > 10) ensure_tile_async(10, wx_t >> (zoom - 10), ty >> (zoom - 10), false);
                if (req_z > 8) ensure_tile_async(8, wx_t >> (zoom - 8), ty >> (zoom - 8), false);
                if (zoom > 5) ensure_tile_async(5, wx_t >> (zoom - 5), ty >> (zoom - 5), false);
                if (zoom > 4) ensure_tile_async(4, wx_t >> (zoom - 4), ty >> (zoom - 4), false);
                int cz = std::min(zoom, 14), cdz = zoom - cz;
                if (show_contours && zoom >= 9) ensure_tile_async(cz, wx_t >> cdz, ty >> cdz, true);
            }
        }
        {
            std::lock_guard<std::mutex> lk(cache_mtx);
            if (tile_bmp_cache.size() > 1500) {
                auto eit = tile_bmp_cache.begin();
                for (int k = 0; k < 300 && eit != tile_bmp_cache.end(); ++k) eit = tile_bmp_cache.erase(eit);
            }
        }
        std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(dc));
        if (gc) gc->SetInterpolationQuality(wxINTERPOLATION_GOOD);
        int rendered_this_frame = 0; bool need_more_frames = false;
        for (int ty = y0; ty <= y1; ++ty) {
            for (int tx = x0; tx <= x1; ++tx) {
                int wx_t = ((tx % max_t) + max_t) % max_t;
                int px0 = int(std::floor((sz.x / 2.0) + (tx - cx) * tile_px));
                int py0 = int(std::floor((sz.y / 2.0) + (ty - cy) * tile_px));
                int px1 = int(std::floor((sz.x / 2.0) + (tx + 1 - cx) * tile_px));
                int py1 = int(std::floor((sz.y / 2.0) + (ty + 1 - cy) * tile_px));
                draw_screen_tile(dc, gc.get(), wx_t, ty, px0, py0, std::max(1, px1 - px0), std::max(1, py1 - py0), req_z, rdz, rendered_this_frame, need_more_frames);
            }
        }
        if (need_more_frames) wxTheApp->CallAfter([this]() { Refresh(false); });
        if (!anim_timer.IsRunning()) {
            std::vector<wxRect> placed_labels;
            std::set<std::string> drawn_lbl_tiles;
            double draw_px = tile_px * (1 << rdz);
            for (int ty = y0; ty <= y1; ++ty) {
                for (int tx = x0; tx <= x1; ++tx) {
                    int wx_t = ((tx % max_t) + max_t) % max_t;
                    int rx = wx_t >> rdz, ry = ty >> rdz;
                    double ox = (sz.x / 2.0) + (tx - cx) * tile_px - (wx_t & ((1 << rdz) - 1)) * tile_px;
                    double oy = (sz.y / 2.0) + (ty - cy) * tile_px - (ty & ((1 << rdz) - 1)) * tile_px;
                    auto draw_lbls = [&](const std::string& key, bool is_cont) {
                        if (!drawn_lbl_tiles.insert(key).second) return;
                        std::lock_guard<std::mutex> lk(cache_mtx);
                        const auto& mp = is_cont ? contour_tiles : base_tiles;
                        auto it = mp.find(key);
                        if (it == mp.end() || !it->second) return;
                        const DecodedTile& tile = *it->second;
                        double sc = draw_px / double(tile.extent ? tile.extent : 4096);
                        for (const auto& lbl : tile.labels) {
                            if ((lbl.is_road && zoom < 14) || (lbl.is_contour && zoom < 13)) continue;
                            if (lbl.is_water && zoom < 10) continue;
                            double icon_w = 0.0;
                            if (lbl.is_poi) {
                                if (lbl.poi_cat == 3) {
                                    if (!show_transit || zoom < 12) continue;
                                } else {
                                    if (!show_pois) continue;
                                    if ((lbl.poi_cat == 1 || lbl.poi_cat == 2 || lbl.poi_cat == 4) && zoom < 13) continue;
                                    if ((lbl.poi_cat == 5 || lbl.poi_cat == 6 || lbl.poi_cat == 7) && zoom < 15) continue;
                                }
                                icon_w = 18.0;
                            }
                            int sx = int(ox + lbl.x * sc), sy = int(oy + lbl.y * sc);
                            if (sx < -40 || sy < -20 || sx > sz.x + 40 || sy > sz.y + 20) continue;
                            wxFont fnt = lbl.is_house ? wxFontInfo(7) : (lbl.is_water ? wxFontInfo(9).Italic() : ((lbl.is_road || lbl.is_contour) ? wxFontInfo(8) : (lbl.is_poi ? wxFontInfo(8).Bold() : wxFontInfo(9).Bold())));
                            dc.SetFont(fnt);
                            wxString wtxt = wxString::FromUTF8(lbl.text);
                            wxSize tsz = dc.GetTextExtent(wtxt);
                            double ca = std::fabs(std::cos(lbl.angle)), sa = std::fabs(std::sin(lbl.angle));
                            int bw = int(std::ceil((tsz.x + icon_w) * ca + tsz.y * sa)) + 8;
                            int bh = int(std::ceil((tsz.x + icon_w) * sa + tsz.y * ca)) + 4;
                            if (lbl.is_poi) bh = std::max(bh, 18);
                            wxRect rc(sx - bw / 2, sy - bh / 2, bw, bh);
                            bool overlap = false;
                            for (const auto& prev : placed_labels) if (prev.Intersects(rc)) { overlap = true; break; }
                            if (overlap) continue;
                            placed_labels.push_back(rc);
                            const wxColour lbl_col = lbl.is_water ? wxColour(45, 105, 165) : (lbl.is_house ? wxColour(115, 105, 92) : (lbl.is_contour ? wxColour(110, 67, 28) : (lbl.is_road ? wxColour(48, 44, 40) : wxColour(28, 26, 24))));
                            auto draw_poi_icon = [&](wxGraphicsContext* g, double cx, double cy) {
                                static const wxColour cat_col[8] = {wxColour(), wxColour(176, 74, 130), wxColour(64, 138, 78), wxColour(52, 104, 186), wxColour(156, 112, 52), wxColour(108, 108, 118), wxColour(32, 150, 170), wxColour(120, 140, 165)};
                                static const char* cat_sym[8] = {"", "★", "▲", "М", "✚", "●", "▣", "✚"};
                                const wxColour& col = cat_col[lbl.poi_cat < 8 ? lbl.poi_cat : 0];
                                if (lbl.poi_cat == 6 || lbl.poi_cat == 7) {
                                    // компактные иконки 14x14 без круга-подложки
                                    g->SetBrush(wxBrush(col));
                                    g->SetPen(wxPen(wxColour(255, 255, 255), 1));
                                    wxGraphicsPath p = g->CreatePath();
                                    if (lbl.poi_cat == 6) {
                                        // сумка/корзина: корпус + ручка
                                        p.AddRectangle(cx - 5.5, cy - 3.0, 11.0, 9.0);
                                        g->FillPath(p);
                                        g->StrokePath(p);
                                        wxGraphicsPath h = g->CreatePath();
                                        h.MoveToPoint(cx - 3.0, cy - 3.0);
                                        h.AddArc(cx, cy - 3.0, 3.0, M_PI, 0, false);
                                        g->StrokePath(h);
                                    } else {
                                        // здание с крестом
                                        p.AddRectangle(cx - 5.5, cy - 6.0, 11.0, 12.0);
                                        g->FillPath(p);
                                        g->StrokePath(p);
                                        g->SetPen(wxPen(*wxWHITE, 1.6));
                                        g->StrokeLine(cx - 2.5, cy, cx + 2.5, cy);
                                        g->StrokeLine(cx, cy - 2.5, cx, cy + 2.5);
                                    }
                                    return;
                                }
                                g->SetBrush(wxBrush(wxColour(255, 255, 255)));
                                g->SetPen(wxPen(wxColour(255, 255, 255), 2));
                                g->DrawEllipse(cx - 8.0, cy - 8.0, 16.0, 16.0);
                                g->SetBrush(wxBrush(col));
                                g->SetPen(wxPen(col, 1));
                                g->DrawEllipse(cx - 6.5, cy - 6.5, 13.0, 13.0);
                                g->SetFont(wxFont(wxFontInfo(8).Bold()), *wxWHITE);
                                wxString sym = wxString::FromUTF8(cat_sym[lbl.poi_cat > 5 ? 0 : lbl.poi_cat]);
                                double tw = 0, th = 0;
                                g->GetTextExtent(sym, &tw, &th);
                                g->DrawText(sym, cx - tw / 2.0, cy - th / 2.0 - 0.5);
                            };
                            if (gc) {
                                gc->PushState();
                                gc->Translate(sx, sy);
                                if (std::fabs(lbl.angle) > 0.01f) gc->Rotate(lbl.angle);
                                const double total_w = tsz.x + icon_w;
                                double tx0 = -total_w / 2.0 + icon_w, ty0 = -tsz.y / 2.0;
                                if (lbl.is_poi) draw_poi_icon(gc.get(), -total_w / 2.0 + 7.0, 0.0);
                                gc->SetFont(fnt, wxColour(255, 255, 255, 225));
                                gc->DrawText(wtxt, tx0 - 1.0, ty0);
                                gc->DrawText(wtxt, tx0 + 1.0, ty0);
                                gc->DrawText(wtxt, tx0, ty0 - 1.0);
                                gc->DrawText(wtxt, tx0, ty0 + 1.0);
                                gc->SetFont(fnt, lbl_col);
                                gc->DrawText(wtxt, tx0, ty0);
                                gc->PopState();
                            } else {
                                dc.SetTextForeground(lbl_col);
                                dc.DrawText(wtxt, rc.x + 4 + int(icon_w), rc.y + 2);
                            }
                        }
                    };
                    draw_lbls("b:" + std::to_string(req_z) + "/" + std::to_string(rx) + "/" + std::to_string(ry), false);
                    if (show_contours && zoom >= 11) draw_lbls("c:" + std::to_string(req_z) + "/" + std::to_string(rx) + "/" + std::to_string(ry), true);
                }
            }
        }
        struct Bucket { double sx = 0, sy = 0; std::vector<const PhotoItem*> items; };
        std::unordered_map<int64_t, Bucket> buckets;
        for (const auto& ph : visible_photos) {
            if (!ph.has_loc) continue;
            double px = (sz.x / 2.0) + (lon_to_tile_x(ph.lon, zoom) - cx) * tile_px;
            double py = (sz.y / 2.0) + (lat_to_tile_y(ph.lat, zoom) - cy) * tile_px;
            if (px < -40 || py < -40 || px > sz.x + 40 || py > sz.y + 40) continue;
            int64_t key = (int64_t(std::floor(px / (pin_size + 10.0))) << 32) ^ int64_t(uint32_t(std::floor(py / (pin_size + 10.0))));
            auto& b = buckets[key]; b.sx += px; b.sy += py; b.items.push_back(&ph);
        }
        screen_clusters.clear();
        fs::path data_root = backend.data_root();
        for (const auto& kv : buckets) {
            const auto& b = kv.second;
            float mx = float(b.sx / b.items.size()), my = float(b.sy / b.items.size());
            std::vector<PhotoItem> items;
            for (const auto* ptr : b.items) items.push_back(*ptr);
            int hh = pin_size / 2 + 3, ps = pin_size, bx = int(mx - ps / 2), by = int(my - ps / 2);
            screen_clusters.push_back({wxRect(int(mx - hh), int(my - hh), hh * 2, hh * 2), items});
            dc.SetPen(wxPen(wxColour(37, 99, 235), 2)); dc.SetBrush(*wxWHITE_BRUSH);
            dc.DrawRoundedRectangle(bx, by, ps, ps, 6);
            const std::string& rel = items[0].preview_rel;
            auto pit = pin_bmp_cache.find(rel);
            if (pit == pin_bmp_cache.end() && !rel.empty()) {
                wxImage im = load_webp_image(data_root / rel.substr(rel[0] == '/' ? 1 : 0));
                if (im.IsOk()) pit = pin_bmp_cache.emplace(rel, wxBitmap(im.Scale(ps - 6, ps - 6, wxIMAGE_QUALITY_BILINEAR))).first;
            }
            if (pit != pin_bmp_cache.end() && pit->second.IsOk()) dc.DrawBitmap(pit->second, bx + 3, by + 3, false);
            if (items.size() > 1) {
                wxString cs = wxString::Format("%zu", items.size());
                dc.SetFont(wxFontInfo(8).Bold()); wxSize csz = dc.GetTextExtent(cs);
                int bw = std::max(18, csz.x + 8);
                dc.SetPen(wxPen(*wxWHITE, 1)); dc.SetBrush(wxBrush(wxColour(37, 99, 235)));
                dc.DrawRoundedRectangle(bx + ps - bw / 2, by - 7, bw, 16, 8);
                dc.SetTextForeground(*wxWHITE); dc.DrawText(cs, bx + ps - csz.x / 2, by - 5);
            }
        }
        if (has_pin) {
            int px = int((sz.x / 2.0) + (lon_to_tile_x(pin_lon, zoom) - cx) * tile_px);
            int py = int((sz.y / 2.0) + (lat_to_tile_y(pin_lat, zoom) - cy) * tile_px);
            dc.SetPen(wxPen(*wxWHITE, 2)); dc.SetBrush(wxBrush(wxColour(220, 38, 38)));
            dc.DrawCircle(px, py - 10, 7); dc.DrawLine(px, py - 3, px, py + 2);
        }            }



    void ZoomAt(double step, wxPoint anchor) {
        target_zoom = std::clamp(target_zoom + step, 4.0, 18.0);
        wxSize sz = GetClientSize();
        double tpx = 256.0 * std::pow(2.0, zoom_f - zoom);
        z_anchor_pt = anchor;
        z_anchor_lon = tile_x_to_lon(lon_to_tile_x(center_lon, zoom) + (z_anchor_pt.x - sz.x / 2.0) / tpx, zoom);
        z_anchor_lat = tile_y_to_lat(lat_to_tile_y(center_lat, zoom) + (z_anchor_pt.y - sz.y / 2.0) / tpx, zoom);
        if (!anim_timer.IsRunning()) anim_timer.Start(16);
    }
    void OnWheel(wxMouseEvent& e) {
        double step = (e.GetWheelRotation() > 0) ? 0.55 : -0.55;
        ZoomAt(step, e.GetPosition());
    }
    void OnMouseDown(wxMouseEvent& e) {
        wxPoint pt = e.GetPosition();
        if (!assign_mode) {
            for (const auto& sc : screen_clusters) if (sc.rect.Contains(pt)) { if (on_cluster_click) on_cluster_click(sc.items); return; }
        }
        wxSize sz = GetClientSize();
        double tpx = 256.0 * std::pow(2.0, zoom_f - zoom);
        double cx = lon_to_tile_x(center_lon, zoom) + (e.GetX() - sz.x / 2.0) / tpx;
        double cy = lat_to_tile_y(center_lat, zoom) + (e.GetY() - sz.y / 2.0) / tpx;
        double clat = tile_y_to_lat(cy, zoom), clon = tile_x_to_lon(cx, zoom);
        has_pin = true; pin_lat = clat; pin_lon = clon; Refresh(false);
        if (assign_mode) {
            assign_mode = false; SetCursor(wxNullCursor);
            auto ids = std::move(assign_photo_ids); assign_photo_ids.clear();
            if (on_map_click) on_map_click(clat, clon, std::move(ids));
            return;
        }
        if (on_map_click) on_map_click(clat, clon, {});
        dragging = true; drag_start = pt; drag_lat = center_lat; drag_lon = center_lon; CaptureMouse();
    }
    void OnMouseUp(wxMouseEvent&) { if (dragging) { dragging = false; ReleaseMouse(); Refresh(false); CheckCenterRegion(); } }
    wxLongLong last_drag_ms = 0;
    void OnMouseMove(wxMouseEvent& e) {
        if (!dragging) return;
        wxLongLong now = wxGetUTCTimeMillis();
        if (now - last_drag_ms < 22) return;
        last_drag_ms = now;
        wxPoint d = e.GetPosition() - drag_start;
        double tpx = 256.0 * std::pow(2.0, zoom_f - zoom);
        center_lon = tile_x_to_lon(lon_to_tile_x(drag_lon, zoom) - d.x / tpx, zoom);
        center_lat = tile_y_to_lat(lat_to_tile_y(drag_lat, zoom) - d.y / tpx, zoom);
        Refresh(false);
    }
};

static wxString safe_wx(const std::string& s) {
    if (s.empty()) return wxString();
    wxString w = wxString::FromUTF8(s);
    if (w.empty()) w = wxString(s.c_str(), wxConvLocal);
    if (w.empty()) w = wxString(s.c_str(), wxConvISO8859_1);
    return w;
}

class TreeFolderData : public wxClientData {
public:
    std::string name;
    std::string rel_path;
    int count = 0;
    TreeFolderData(std::string n, std::string rp, int c) : name(std::move(n)), rel_path(std::move(rp)), count(c) {}
};
class TreePhotoData : public wxClientData {
public:
    int photo_idx; // индекс в shown_photo_idxs
    explicit TreePhotoData(int idx) : photo_idx(idx) {}
};

class MainFrame : public wxFrame {
    LocalBackend& backend;
    wxPanel* left_panel;
    wxSlider *y_from, *y_to;
    wxStaticText *y_lbl, *pt_lbl, *status_lbl, *folder_lbl;
    wxCheckBox *chk_unplaced, *chk_contours, *chk_autodl, *chk_pois, *chk_transit;
    wxChoice *sort_choice, *view_choice;
    wxTextCtrl *tag_search;
    wxSplitterWindow *ph_split;
    wxPanel *list_holder;
    wxTreeListCtrl *photo_tree;
    wxListBox *photo_list, *dl_list;
    wxPanel *thumb_strip;
    wxSpinCtrl *year_spin;
    wxGauge *gauge;
    ThorvgMapPanel* map_panel;
    wxTimer timer;

    std::vector<PhotoItem> all_photos;
    std::vector<int> shown_photo_idxs;
    std::vector<std::string> dl_codes;
    std::vector<wxImage> thumb_imgs;
    size_t thumb_extra = 0;
    bool was_progress_active = false;
    bool progress_message_shown = false;
    bool in_apply_filter = false;
    bool indexing_busy = false;
    double picked_lat = 0.0, picked_lon = 0.0;
    bool has_picked = false;
    int max_year = wxDateTime::Now().GetYear();
    std::string saved_folder;
    std::set<std::string> hidden_folders;

    void update_folder_lbl() {
        folder_lbl->SetLabel(saved_folder.empty()
                                 ? wxString::FromUTF8("Папка: не выбрана")
                                 : wxString::FromUTF8("Папка: ") + safe_wx(saved_folder));
        folder_lbl->SetToolTip(safe_wx(saved_folder));
    }

    void export_meta_async() {
        std::string folder = saved_folder;
        if (folder.empty()) return;
        std::thread([this, folder]() { backend.export_folder_meta(folder); }).detach();
    }

    bool tree_view_active() const { return view_choice && view_choice->GetSelection() == 1; }

    bool is_photo_hidden(const PhotoItem& p) const {
        if (!tree_view_active() || hidden_folders.empty()) return false;
        std::string rel = p.original_path;
        std::replace(rel.begin(), rel.end(), '\\', '/');
        if (!saved_folder.empty() && rel.rfind(saved_folder, 0) == 0) {
            rel = rel.substr(saved_folder.size());
            while (!rel.empty() && rel[0] == '/') rel.erase(rel.begin());
        }
        size_t pos = 0;
        while ((pos = rel.find('/', pos)) != std::string::npos) {
            if (hidden_folders.count("/" + rel.substr(0, pos))) return true;
            ++pos;
        }
        return false;
    }

    void update_map_photos() {
        std::vector<PhotoItem> vis;
        for (const auto& p : all_photos) {
            if (!p.has_loc) continue;
            if (is_photo_hidden(p)) continue;
            vis.push_back(p);
        }
        map_panel->SetPhotos(std::move(vis));
    }

    bool confirm_folder_action(size_t photo_count) const {
        if (!tree_view_active()) return true;
        wxTreeListItems sels;
        photo_tree->GetSelections(sels);
        for (size_t i = 0; i < sels.size(); ++i)
            if (dynamic_cast<TreeFolderData*>(photo_tree->GetItemData(sels[i])) != nullptr)
                return wxMessageBox(wxString::Format(wxString::FromUTF8("Выбрана папка (всего фото: %zu). Применить действие ко всем фотографиям внутри?"), photo_count),
                                    wxString::FromUTF8("Подтверждение"), wxYES_NO | wxICON_QUESTION, const_cast<MainFrame*>(this)) == wxYES;
        return true;
    }

    std::vector<int> get_selected_photo_indices() const {
        if (tree_view_active()) {
            wxTreeListItems sels;
            photo_tree->GetSelections(sels);
            std::set<int> seen;
            std::vector<int> out;
            std::function<void(wxTreeListItem)> collect = [&](wxTreeListItem id) {
                if (auto* pd = dynamic_cast<TreePhotoData*>(photo_tree->GetItemData(id))) {
                    if (pd->photo_idx >= 0 && pd->photo_idx < int(shown_photo_idxs.size())) {
                        int gi = shown_photo_idxs[pd->photo_idx];
                        if (!seen.count(gi)) { seen.insert(gi); out.push_back(gi); }
                    }
                    return;
                }
                wxTreeListItem ch = photo_tree->GetFirstChild(id);
                while (ch.IsOk()) { collect(ch); ch = photo_tree->GetNextSibling(ch); }
            };
            for (size_t i = 0; i < sels.size(); ++i) collect(sels[i]);
            return out;
        }
        wxArrayInt sel;
        photo_list->GetSelections(sel);
        std::vector<int> out;
        for (size_t i = 0; i < sel.size(); ++i)
            if (sel[i] >= 0 && sel[i] < int(shown_photo_idxs.size()) && shown_photo_idxs[sel[i]] >= 0 && shown_photo_idxs[sel[i]] < int(all_photos.size()))
                out.push_back(shown_photo_idxs[sel[i]]);
        return out;
    }

    void rebuild_photo_tree() {
        std::set<std::string> expanded_folders;
        std::set<int> selected_photo_ids;
        std::set<std::string> selected_folder_paths;
        {
            std::function<void(wxTreeListItem)> scan = [&](wxTreeListItem id) {
                wxTreeListItem ch = photo_tree->GetFirstChild(id);
                while (ch.IsOk()) {
                    if (auto* fd = dynamic_cast<TreeFolderData*>(photo_tree->GetItemData(ch))) {
                        if (photo_tree->IsExpanded(ch)) expanded_folders.insert(fd->rel_path);
                        if (photo_tree->IsSelected(ch)) selected_folder_paths.insert(fd->rel_path);
                    } else if (auto* pd = dynamic_cast<TreePhotoData*>(photo_tree->GetItemData(ch))) {
                        if (photo_tree->IsSelected(ch) && pd->photo_idx >= 0 && pd->photo_idx < int(shown_photo_idxs.size()))
                            selected_photo_ids.insert(all_photos[shown_photo_idxs[pd->photo_idx]].id);
                    }
                    scan(ch);
                    ch = photo_tree->GetNextSibling(ch);
                }
            };
            if (photo_tree->GetRootItem().IsOk()) scan(photo_tree->GetRootItem());
        }
        photo_tree->Freeze();
        photo_tree->DeleteAllItems();
        wxTreeListItem tree_root = photo_tree->GetRootItem();
        std::map<std::string, wxTreeListItem> folders;
        for (int pos_i = 0; pos_i < int(shown_photo_idxs.size()); ++pos_i) {
            int idx = shown_photo_idxs[pos_i];
            const auto& p = all_photos[idx];
            std::string rel = p.original_path;
            if (!saved_folder.empty() && rel.rfind(saved_folder, 0) == 0) {
                rel = rel.substr(saved_folder.size());
                while (!rel.empty() && (rel[0] == '/' || rel[0] == '\\')) rel.erase(rel.begin());
            }
            std::string y_str = (p.year > 0) ? std::to_string(p.year) : "?";
            wxTreeListItem parent = tree_root;
            std::string prefix;
            size_t pos = 0;
            while (true) {
                size_t slash = rel.find_first_of("/\\", pos);
                if (slash == std::string::npos) {
                    std::string part = rel.substr(pos);
                    wxTreeListItem pid = photo_tree->AppendItem(parent, safe_wx((p.has_loc ? "[GPS] " : "[нет места] ") + part + " (" + y_str + ")"),
                                           -1, -1, new TreePhotoData(pos_i));
                    photo_tree->CheckItem(pid, wxCHK_CHECKED);
                    break;
                }
                std::string part = rel.substr(pos, slash - pos);
                prefix += "/" + part;
                auto it = folders.find(prefix);
                if (it == folders.end()) {
                    wxTreeListItem id = photo_tree->AppendItem(parent, safe_wx(part), -1, -1, new TreeFolderData{part, prefix, 0});
                    photo_tree->CheckItem(id, hidden_folders.count(prefix) ? wxCHK_UNCHECKED : wxCHK_CHECKED);
                    it = folders.emplace(prefix, id).first;
                }
                parent = it->second;
                pos = slash + 1;
            }
        }
        std::function<int(wxTreeListItem)> count = [&](wxTreeListItem id) -> int {
            int n = 0;
            wxTreeListItem ch = photo_tree->GetFirstChild(id);
            while (ch.IsOk()) {
                if (dynamic_cast<TreePhotoData*>(photo_tree->GetItemData(ch))) n += 1;
                else n += count(ch);
                ch = photo_tree->GetNextSibling(ch);
            }
            if (auto* fd = dynamic_cast<TreeFolderData*>(photo_tree->GetItemData(id))) {
                fd->count = n;
                photo_tree->SetItemText(id, safe_wx(fd->name + " (" + std::to_string(n) + ")"));
            }
            return n;
        };
        count(tree_root);
        wxTreeListItem first_sel;
        {
            std::function<void(wxTreeListItem)> restore = [&](wxTreeListItem id) {
                wxTreeListItem ch = photo_tree->GetFirstChild(id);
                while (ch.IsOk()) {
                    if (auto* fd = dynamic_cast<TreeFolderData*>(photo_tree->GetItemData(ch))) {
                        if (expanded_folders.count(fd->rel_path)) photo_tree->Expand(ch);
                        if (selected_folder_paths.count(fd->rel_path)) {
                            photo_tree->Select(ch);
                            if (!first_sel.IsOk()) first_sel = ch;
                        }
                    } else if (auto* pd = dynamic_cast<TreePhotoData*>(photo_tree->GetItemData(ch))) {
                        if (pd->photo_idx >= 0 && pd->photo_idx < int(shown_photo_idxs.size()) &&
                            selected_photo_ids.count(all_photos[shown_photo_idxs[pd->photo_idx]].id)) {
                            photo_tree->Select(ch);
                            if (!first_sel.IsOk()) first_sel = ch;
                        }
                    }
                    restore(ch);
                    ch = photo_tree->GetNextSibling(ch);
                }
            };
            restore(tree_root);
        }
        photo_tree->Thaw();
        if (first_sel.IsOk()) {
            photo_tree->EnsureVisible(first_sel);
            wxTheApp->CallAfter([this, first_sel]() { if (first_sel.IsOk()) photo_tree->EnsureVisible(first_sel); });
        }
    }

    void update_thumb_strip() {
        thumb_imgs.clear(); thumb_extra = 0;
        auto idxs = get_selected_photo_indices();
        if (!idxs.empty()) {
            const auto& first = all_photos[idxs[0]];
            if (first.year >= 1950 && first.year <= max_year) year_spin->SetValue(first.year);
            size_t lim = std::min<size_t>(idxs.size(), 4);
            for (size_t k = 0; k < lim; ++k) {
                const auto& rel = all_photos[idxs[k]].preview_rel;
                if (rel.empty()) continue;
                wxImage im = load_webp_image(backend.data_root() / rel.substr(rel[0] == '/' ? 1 : 0));
                if (im.IsOk()) thumb_imgs.push_back(std::move(im));
            }
            if (idxs.size() > lim) thumb_extra = idxs.size() - lim;
        }
        thumb_strip->Refresh();
    }

    void run_index_folder(const std::string& folder) {
        if (folder.empty() || indexing_busy) return;
        indexing_busy = true;
        saved_folder = folder;
        { std::ofstream out(backend.data_root() / "last_folder.txt"); out << folder; }
        update_folder_lbl();
        status_lbl->SetLabel(wxString::FromUTF8("Индексация папки..."));
        std::thread([this, folder]() {
            backend.index_folder(folder, chk_autodl->GetValue());
            wxTheApp->CallAfter([this]() { indexing_busy = false; status_lbl->SetLabel(wxString::FromUTF8("Индексация завершена")); reload_photos(); reload_downloaded(); map_panel->ClearTileCache(); });
        }).detach();
    }

public:
    MainFrame(LocalBackend& be) : wxFrame(nullptr, wxID_ANY, wxString::FromUTF8("Фотокарта (C++ / wxWidgets + ThorVG)"), wxDefaultPosition, wxSize(1360, 820)), backend(be), timer(this) {
        { std::ifstream f(backend.data_root() / "last_folder.txt"); if (f) std::getline(f, saved_folder); }
        auto* split = new wxSplitterWindow(this);        left_panel = new wxPanel(split);
        auto* vbox = new wxBoxSizer(wxVERTICAL);

        char yb[64]; snprintf(yb, sizeof(yb), "Годы: 1950 - %d", max_year);
        y_lbl = new wxStaticText(left_panel, wxID_ANY, wxString::FromUTF8(yb));
        vbox->Add(y_lbl, 0, wxALL, 4);
        auto* yrow = new wxBoxSizer(wxHORIZONTAL);
        y_from = new wxSlider(left_panel, wxID_ANY, 1950, 1950, max_year);
        y_to = new wxSlider(left_panel, wxID_ANY, max_year, 1950, max_year);
        yrow->Add(y_from, 1, wxRIGHT, 4); yrow->Add(y_to, 1);
        vbox->Add(yrow, 0, wxEXPAND | wxLEFT | wxRIGHT, 4);

        auto* dir_row = new wxBoxSizer(wxHORIZONTAL);
        auto* btn_dir = new wxButton(left_panel, wxID_ANY, wxString::FromUTF8("Выбрать папку с фото..."));
        auto* btn_rescan = new wxButton(left_panel, wxID_ANY, wxString::FromUTF8("Обновить"));
        dir_row->Add(btn_dir, 1, wxRIGHT, 4); dir_row->Add(btn_rescan, 0);
        vbox->Add(dir_row, 0, wxEXPAND | wxALL, 4);
        folder_lbl = new wxStaticText(left_panel, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize, wxST_ELLIPSIZE_START);
        folder_lbl->SetForegroundColour(wxColour(110, 110, 110));
        vbox->Add(folder_lbl, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 4);
        update_folder_lbl();

        auto* ph_hdr = new wxBoxSizer(wxHORIZONTAL);
        ph_hdr->Add(new wxStaticText(left_panel, wxID_ANY, wxString::FromUTF8("Фото:")), 1, wxALIGN_CENTER_VERTICAL);
        wxString sort_opts[] = {
            wxString::FromUTF8("По дате ↓"),
            wxString::FromUTF8("По дате ↑"),
            wxString::FromUTF8("По имени А-Я"),
            wxString::FromUTF8("По имени Я-А")
        };
        wxString view_opts[] = { wxString::FromUTF8("Список"), wxString::FromUTF8("Дерево") };
        view_choice = new wxChoice(left_panel, wxID_ANY, wxDefaultPosition, wxDefaultSize, 2, view_opts);
        view_choice->SetSelection(1);
        ph_hdr->Add(view_choice, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
        sort_choice = new wxChoice(left_panel, wxID_ANY, wxDefaultPosition, wxDefaultSize, 4, sort_opts);
        sort_choice->SetSelection(0);
        ph_hdr->Add(sort_choice, 0, wxALIGN_CENTER_VERTICAL);
        vbox->Add(ph_hdr, 0, wxEXPAND | wxLEFT | wxRIGHT, 4);

        auto* ph_opts = new wxBoxSizer(wxHORIZONTAL);
        chk_unplaced = new wxCheckBox(left_panel, wxID_ANY, wxString::FromUTF8("Без места"));
        ph_opts->Add(chk_unplaced, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 14);
        chk_autodl = new wxCheckBox(left_panel, wxID_ANY, wxString::FromUTF8("Автозагрузка карт"));
        ph_opts->Add(chk_autodl, 0, wxALIGN_CENTER_VERTICAL);
        vbox->Add(ph_opts, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 4);

        tag_search = new wxTextCtrl(left_panel, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize,
                                    0);
        tag_search->SetHint(wxString::FromUTF8("Поиск по тегам (через запятую)..."));
        vbox->Add(tag_search, 0, wxEXPAND | wxALL, 4);

        ph_split = new wxSplitterWindow(left_panel, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxSP_LIVE_UPDATE | wxSP_3DSASH);
        ph_split->SetMinimumPaneSize(60);
        list_holder = new wxPanel(ph_split);
        auto* lh_sizer = new wxBoxSizer(wxVERTICAL);
        photo_list = new wxListBox(list_holder, wxID_ANY, wxDefaultPosition, wxDefaultSize, 0, nullptr, wxLB_EXTENDED);
        photo_tree = new wxTreeListCtrl(list_holder, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                                        wxTL_DEFAULT_STYLE | wxTL_MULTIPLE | wxTL_CHECKBOX | wxTL_NO_HEADER);
        photo_tree->AppendColumn(wxString::FromUTF8("Фото"));
        photo_tree->SetColumnWidth(0, 360);
        photo_list->Hide();
        photo_tree->Show(true);
        lh_sizer->Add(photo_list, 1, wxEXPAND);
        lh_sizer->Add(photo_tree, 1, wxEXPAND);
        list_holder->SetSizer(lh_sizer);
        thumb_strip = new wxPanel(ph_split, wxID_ANY);
        thumb_strip->SetBackgroundStyle(wxBG_STYLE_PAINT);

        thumb_strip->Bind(wxEVT_PAINT, [this](wxPaintEvent&) {
            wxAutoBufferedPaintDC dc(thumb_strip);
            dc.SetBackground(wxBrush(thumb_strip->GetBackgroundColour()));
            dc.Clear();
            wxSize sz = thumb_strip->GetClientSize();
            if (thumb_imgs.empty() || sz.x <= 20 || sz.y <= 20) {
                dc.SetTextForeground(wxColour(130, 130, 130));
                wxString hint = wxString::FromUTF8("Выберите фото выше (можно тянуть границу)");
                wxSize hsz = dc.GetTextExtent(hint);
                dc.DrawText(hint, std::max(4, (sz.x - hsz.x) / 2), std::max(4, (sz.y - hsz.y) / 2));
                return;
            }
            int n = int(thumb_imgs.size()), pad = 6;
            int max_h = std::max(24, sz.y - pad * 2);
            int max_w = std::max(24, (sz.x - pad * (n + 1) - (thumb_extra > 0 ? 32 : 0)) / n);
            std::vector<wxBitmap> bmps;
            int total_w = 0;
            for (const auto& im : thumb_imgs) {
                int nh = max_h, nw = std::max(16, int(std::lround(double(im.GetWidth()) * nh / im.GetHeight())));
                if (nw > max_w) { nw = max_w; nh = std::max(16, int(std::lround(double(im.GetHeight()) * nw / im.GetWidth()))); }
                bmps.emplace_back(im.Scale(nw, nh, wxIMAGE_QUALITY_BILINEAR));
                total_w += nw;
            }
            total_w += pad * (n - 1) + (thumb_extra > 0 ? 30 : 0);
            int cur_x = std::max(pad, (sz.x - total_w) / 2);
            for (const auto& b : bmps) {
                int by = (sz.y - b.GetHeight()) / 2;
                dc.SetPen(wxPen(wxColour(180, 180, 180), 1));
                dc.DrawRectangle(cur_x - 1, by - 1, b.GetWidth() + 2, b.GetHeight() + 2);
                dc.DrawBitmap(b, cur_x, by, false);
                cur_x += b.GetWidth() + pad;
            }
            if (thumb_extra > 0) { dc.SetTextForeground(wxColour(60, 60, 60)); dc.DrawText(wxString::Format("+%zu", thumb_extra), cur_x, sz.y / 2 - 8); }
        });
        ph_split->SplitHorizontally(list_holder, thumb_strip, -135);
        ph_split->SetSashGravity(0.75);
        vbox->Add(ph_split, 1, wxEXPAND | wxALL, 4);

        auto* yr_row = new wxBoxSizer(wxHORIZONTAL);
        yr_row->Add(new wxStaticText(left_panel, wxID_ANY, wxString::FromUTF8("Год:")), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
        year_spin = new wxSpinCtrl(left_panel, wxID_ANY, std::to_string(max_year), wxDefaultPosition, wxSize(134, -1), wxSP_ARROW_KEYS, 1950, max_year, max_year);
        auto* btn_set_year = new wxButton(left_panel, wxID_ANY, wxString::FromUTF8("Присвоить год"));
        auto* btn_rot_l = new wxButton(left_panel, wxID_ANY, wxString::FromUTF8("-90°"), wxDefaultPosition, wxSize(46, -1));
        auto* btn_rot_r = new wxButton(left_panel, wxID_ANY, wxString::FromUTF8("+90°"), wxDefaultPosition, wxSize(46, -1));
        yr_row->Add(year_spin, 0, wxRIGHT, 4); yr_row->Add(btn_set_year, 1, wxRIGHT, 4); yr_row->Add(btn_rot_l, 0, wxRIGHT, 2); yr_row->Add(btn_rot_r, 0);
        vbox->Add(yr_row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 4);

        auto* btn_bind = new wxButton(left_panel, wxID_ANY, wxString::FromUTF8("Привязать фото к точке"));
        vbox->Add(btn_bind, 0, wxEXPAND | wxALL, 4);
        pt_lbl = new wxStaticText(left_panel, wxID_ANY, wxString::FromUTF8("Точка: кликните по карте"));
        vbox->Add(pt_lbl, 0, wxLEFT | wxRIGHT, 4);

        auto* opt_row = new wxBoxSizer(wxHORIZONTAL);
        chk_contours = new wxCheckBox(left_panel, wxID_ANY, wxString::FromUTF8("Линии высот"));
        auto* btn_pin_sm = new wxButton(left_panel, wxID_ANY, "-", wxDefaultPosition, wxSize(38, -1));
        auto* btn_pin_lg = new wxButton(left_panel, wxID_ANY, "+", wxDefaultPosition, wxSize(38, -1));
        opt_row->Add(chk_contours, 1, wxALIGN_CENTER_VERTICAL);
        opt_row->Add(new wxStaticText(left_panel, wxID_ANY, wxString::FromUTF8("Миниатюры:")), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
        opt_row->Add(btn_pin_sm, 0, wxRIGHT, 2); opt_row->Add(btn_pin_lg, 0);
        vbox->Add(opt_row, 0, wxEXPAND | wxALL, 4);

        chk_pois = new wxCheckBox(left_panel, wxID_ANY, wxString::FromUTF8("Места"));
        chk_pois->SetValue(true);
        chk_transit = new wxCheckBox(left_panel, wxID_ANY, wxString::FromUTF8("Транспорт"));
        chk_transit->SetValue(true);
        auto* layers_row = new wxBoxSizer(wxHORIZONTAL);
        layers_row->Add(chk_pois, 1, wxALIGN_CENTER_VERTICAL);
        layers_row->Add(chk_transit, 1, wxALIGN_CENTER_VERTICAL | wxLEFT, 6);
        vbox->Add(layers_row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 4);

        vbox->Add(new wxStaticText(left_panel, wxID_ANY, wxString::FromUTF8("Скачанные карты:")), 0, wxLEFT | wxTOP, 4);
        dl_list = new wxListBox(left_panel, wxID_ANY, wxDefaultPosition, wxSize(-1, 100));
        vbox->Add(dl_list, 0, wxEXPAND | wxALL, 4);

        auto* btn_del = new wxButton(left_panel, wxID_ANY, wxString::FromUTF8("Удалить выбранную карту"));
        vbox->Add(btn_del, 0, wxEXPAND | wxLEFT | wxRIGHT, 4);

        gauge = new wxGauge(left_panel, wxID_ANY, 100); gauge->Hide();
        vbox->Add(gauge, 0, wxEXPAND | wxALL, 4);
        status_lbl = new wxStaticText(left_panel, wxID_ANY, wxString::FromUTF8("Готово"));
        vbox->Add(status_lbl, 0, wxEXPAND | wxALL, 4);

        auto* outer = new wxBoxSizer(wxVERTICAL);
        outer->Add(vbox, 1, wxEXPAND | wxLEFT | wxRIGHT, 8);
        left_panel->SetSizer(outer);

        map_panel = new ThorvgMapPanel(split, backend);
        split->SplitVertically(left_panel, map_panel, 420);
        auto* root_sizer = new wxBoxSizer(wxVERTICAL);
        root_sizer->Add(split, 1, wxEXPAND);
        SetSizer(root_sizer);

        map_panel->on_region_downloaded = [this]() { reload_downloaded(); };
        map_panel->on_cluster_click = [this](const std::vector<PhotoItem>& src_items) {
            auto items = src_items;
            wxDialog dlg(this, wxID_ANY, wxString::FromUTF8("Фотографии точки"), wxDefaultPosition, wxSize(780, 520));
            auto* sizer = new wxBoxSizer(wxVERTICAL);
            auto* lb = new wxListBox(&dlg, wxID_ANY, wxDefaultPosition, wxDefaultSize, 0, nullptr, wxLB_EXTENDED);
            for (const auto& it : items) lb->Append(safe_wx(it.name + " (" + (it.year > 0 ? std::to_string(it.year) : "?") + ")"));
            lb->SetSelection(0);
            auto* preview = new wxStaticBitmap(&dlg, wxID_ANY, wxBitmap(300, 240));
            auto load_prev = [&](int idx) {
                if (idx < 0 || idx >= int(items.size()) || items[idx].preview_rel.empty()) return;
                const auto& rel = items[idx].preview_rel;
                wxImage im = load_webp_image(backend.data_root() / rel.substr(rel[0] == '/' ? 1 : 0));
                if (!im.IsOk()) return;
                int nw = 300, nh = int(std::lround(double(im.GetHeight()) * 300.0 / im.GetWidth()));
                if (nh > 260) { nh = 260; nw = int(std::lround(double(im.GetWidth()) * 260.0 / im.GetHeight())); }
                preview->SetBitmap(wxBitmap(im.Scale(nw, nh, wxIMAGE_QUALITY_BILINEAR)));
                dlg.Layout();
            };
            load_prev(0);
            auto first_sel = [&]() { wxArrayInt sels; lb->GetSelections(sels); return sels.empty() ? wxNOT_FOUND : sels[0]; };
            lb->Bind(wxEVT_LISTBOX, [&](wxCommandEvent&) { load_prev(first_sel()); });

            auto* tag_row = new wxBoxSizer(wxHORIZONTAL);
            tag_row->Add(new wxStaticText(&dlg, wxID_ANY, wxString::FromUTF8("Теги:")), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
            auto* tag_edit = new wxTextCtrl(&dlg, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize, wxTE_PROCESS_ENTER);
            tag_row->Add(tag_edit, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
            auto* b_sel_all = new wxButton(&dlg, wxID_ANY, wxString::FromUTF8("Выбрать все"));
            tag_row->Add(b_sel_all, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
            auto* b_save_tags = new wxButton(&dlg, wxID_ANY, wxString::FromUTF8("Сохранить теги"));
            tag_row->Add(b_save_tags, 0, wxALIGN_CENTER_VERTICAL);
            auto upd_tag_field = [&]() {
                wxArrayInt sels;
                lb->GetSelections(sels);
                if (sels.empty() || sels[0] >= int(items.size())) return;
                if (sels.size() == 1) tag_edit->SetValue(safe_wx(items[sels[0]].tags));
                else {
                    tag_edit->Clear();
                    tag_edit->SetHint(wxString::FromUTF8("Добавить теги ко всем выделенным (через запятую)..."));
                }
            };
            upd_tag_field();
            lb->Bind(wxEVT_LISTBOX, [&](wxCommandEvent&) { load_prev(first_sel()); upd_tag_field(); });
            b_sel_all->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) { for (unsigned i = 0; i < lb->GetCount(); ++i) lb->Select(i); load_prev(first_sel()); upd_tag_field(); });
            auto save_tags = [&]() {
                wxArrayInt sels;
                lb->GetSelections(sels);
                if (sels.empty()) return;
                std::vector<int> pids;
                for (size_t i = 0; i < sels.size(); ++i) if (sels[i] < int(items.size())) pids.push_back(items[sels[i]].id);
                bool single = pids.size() == 1;
                std::string raw = std::string(tag_edit->GetValue().utf8_str());
                for (size_t i = 0; i < sels.size(); ++i) {
                    if (sels[i] >= int(items.size())) continue;
                    int pid = items[sels[i]].id;
                    std::string res = single ? backend.set_photo_tags(pid, raw) : backend.add_photo_tags(pid, raw);
                    items[sels[i]].tags = res;
                    for (auto& ph : all_photos) if (ph.id == pid) ph.tags = res;
                }
                apply_year_filter();
                export_meta_async();
            };
            b_save_tags->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) { save_tags(); });
            tag_edit->Bind(wxEVT_TEXT_ENTER, [&](wxCommandEvent&) { save_tags(); });

            auto* row = new wxBoxSizer(wxHORIZONTAL);
            row->Add(lb, 1, wxEXPAND | wxALL, 6); row->Add(preview, 0, wxALIGN_CENTER_VERTICAL | wxALL, 6);
            sizer->Add(row, 1, wxEXPAND);
            sizer->Add(tag_row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 6);
            auto* btns = new wxBoxSizer(wxHORIZONTAL);
            auto* b_rl = new wxButton(&dlg, wxID_ANY, wxString::FromUTF8("-90°"), wxDefaultPosition, wxSize(46, -1));
            auto* b_rr = new wxButton(&dlg, wxID_ANY, wxString::FromUTF8("+90°"), wxDefaultPosition, wxSize(46, -1));
            auto* b_dir = new wxButton(&dlg, wxID_ANY, wxString::FromUTF8("В папку"));
            auto* b_open = new wxButton(&dlg, wxID_ANY, wxString::FromUTF8("Оригинал"));
            auto* b_move = new wxButton(&dlg, wxID_ANY, wxString::FromUTF8("Переместить"));
            auto* b_unpin = new wxButton(&dlg, wxID_ANY, wxString::FromUTF8("Убрать с карты"));
            btns->Add(b_rl, 0, wxRIGHT, 2); btns->Add(b_rr, 0, wxRIGHT, 6);
            btns->Add(b_dir, 0, wxRIGHT, 6); btns->Add(b_open, 0, wxRIGHT, 6); btns->Add(b_move, 0, wxRIGHT, 6); btns->Add(b_unpin, 0, wxRIGHT, 6);
            btns->Add(new wxButton(&dlg, wxID_CANCEL, wxString::FromUTF8("Закрыть")), 0);
            sizer->Add(btns, 0, wxALIGN_RIGHT | wxALL, 6);
            dlg.SetSizer(sizer);

            b_dir->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) { int idx = first_sel(); if (idx != wxNOT_FOUND) reveal_in_file_manager(items[idx].original_path); });
            b_open->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) { int idx = first_sel(); if (idx != wxNOT_FOUND) wxLaunchDefaultBrowser(path_to_file_uri(u8_to_path(items[idx].original_path))); });
            b_move->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) {
                wxArrayInt sels; lb->GetSelections(sels);
                std::vector<int> pids;
                for (size_t i = 0; i < sels.size(); ++i) if (sels[i] >= 0 && sels[i] < int(items.size())) pids.push_back(items[sels[i]].id);
                if (pids.empty()) return;
                dlg.EndModal(wxID_OK); status_lbl->SetLabel(wxString::FromUTF8("Кликните новое место...")); map_panel->StartAssign(std::move(pids));
            });
            b_unpin->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) { int idx = first_sel(); if (idx == wxNOT_FOUND) return; int pid = items[idx].id; dlg.EndModal(wxID_OK); std::thread([this, pid]() { backend.clear_photo_location(pid); wxTheApp->CallAfter([this]() { reload_photos(); export_meta_async(); }); }).detach(); });
            auto rot_dlg = [&](int deg) { int idx = first_sel(); if (idx == wxNOT_FOUND) return; int pid = items[idx].id; std::thread([this, &load_prev, idx, pid, deg]() { backend.rotate_photo(pid, deg); wxTheApp->CallAfter([this, &load_prev, idx]() { map_panel->ClearPinCache(); update_thumb_strip(); load_prev(idx); export_meta_async(); }); }).detach(); };
            b_rl->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) { rot_dlg(-90); });
            b_rr->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) { rot_dlg(90); });
            dlg.ShowModal();
        };
        map_panel->CheckCenterRegion();

        map_panel->on_map_click = [this](double lat, double lon, std::vector<int> assign_pids) {
            picked_lat = lat; picked_lon = lon; has_picked = true;
            char b[64]; snprintf(b, sizeof(b), "Точка: %.5f, %.5f", lat, lon);
            pt_lbl->SetLabel(wxString::FromUTF8(b));
            if (!assign_pids.empty()) {
                std::thread([this, assign_pids = std::move(assign_pids), lat, lon]() {
                    for (int pid : assign_pids) backend.set_photo_location(pid, lat, lon);
                    wxTheApp->CallAfter([this]() { reload_photos(); export_meta_async(); });
                }).detach();
            }
        };

        auto on_y = [this](wxCommandEvent&) {
            if (y_from->GetValue() > y_to->GetValue()) y_to->SetValue(y_from->GetValue());
            char b[64]; snprintf(b, sizeof(b), "Годы: %d - %d", y_from->GetValue(), y_to->GetValue());
            y_lbl->SetLabel(wxString::FromUTF8(b));
            apply_year_filter();
        };
        y_from->Bind(wxEVT_SLIDER, on_y); y_to->Bind(wxEVT_SLIDER, on_y);

        auto toggle_contours = [this]() { bool next = !chk_contours->GetValue(); chk_contours->SetValue(next); map_panel->SetContours(next); };
        map_panel->on_toggle_contours = toggle_contours;
        chk_contours->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent&) { map_panel->SetContours(chk_contours->GetValue()); });
        chk_pois->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent&) { map_panel->SetPois(chk_pois->GetValue()); });
        chk_transit->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent&) { map_panel->SetTransit(chk_transit->GetValue()); });
        Bind(wxEVT_CHAR_HOOK, [this, toggle_contours](wxKeyEvent& e) {
            if (wxDynamicCast(FindFocus(), wxTextCtrl) || wxDynamicCast(FindFocus(), wxSpinCtrl) || e.ControlDown() || e.AltDown()) { e.Skip(); return; }
            int k = e.GetKeyCode(); wxChar uc = e.GetUnicodeKey();
            if (k == 'H' || k == 'h' || uc == L'H' || uc == L'h' || uc == L'Р' || uc == L'р') { toggle_contours(); return; }
            if (k == '+' || k == '=' || k == WXK_NUMPAD_ADD) { map_panel->ZoomBy(1.0); return; }
            if (k == '-' || k == WXK_NUMPAD_SUBTRACT) { map_panel->ZoomBy(-1.0); return; }
            double step = e.ShiftDown() ? 320.0 : 120.0;
            if (k == 'W' || k == 'w' || uc == L'Ц' || uc == L'ц') { map_panel->PanByPixels(0, -step); return; }
            if (k == 'S' || k == 's' || uc == L'Ы' || uc == L'ы') { map_panel->PanByPixels(0, step); return; }
            if (k == 'A' || k == 'a' || uc == L'Ф' || uc == L'ф') { map_panel->PanByPixels(-step, 0); return; }
            if (k == 'D' || k == 'd' || uc == L'В' || uc == L'в') { map_panel->PanByPixels(step, 0); return; }
            e.Skip();
        });

        btn_pin_sm->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { map_panel->ChangePinSize(-10); });
        btn_pin_lg->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { map_panel->ChangePinSize(10); });
        chk_unplaced->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent&) { reload_photos(); });
        sort_choice->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) { apply_year_filter(); });
        view_choice->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) {
            bool tree = tree_view_active();
            photo_list->Show(!tree);
            photo_tree->Show(tree);
            list_holder->Layout();
            apply_year_filter();
        });
        if (tag_search) tag_search->Bind(wxEVT_TEXT, [this](wxCommandEvent&) { apply_year_filter(); });

        photo_list->Bind(wxEVT_LISTBOX, [this](wxCommandEvent&) { if (!in_apply_filter) update_thumb_strip(); });
        photo_tree->Bind(wxEVT_TREELIST_SELECTION_CHANGED, [this](wxTreeListEvent& e) {
            if (!in_apply_filter) update_thumb_strip();
            wxTreeListItem cur = e.GetItem();
            if (cur.IsOk()) photo_tree->EnsureVisible(cur);
        });
        auto on_photo_activate = [this]() {
            auto idxs = get_selected_photo_indices(); if (idxs.empty()) return;
            const auto& ph = all_photos[idxs[0]];
            if (ph.has_loc) map_panel->CenterOn(ph.lat, ph.lon, 15);
            else wxLaunchDefaultBrowser(path_to_file_uri(u8_to_path(ph.original_path)));
        };
        photo_list->Bind(wxEVT_LISTBOX_DCLICK, [on_photo_activate](wxCommandEvent&) { on_photo_activate(); });
        photo_tree->Bind(wxEVT_TREELIST_ITEM_ACTIVATED, [on_photo_activate](wxTreeListEvent&) { on_photo_activate(); });
        photo_tree->Bind(wxEVT_TREELIST_ITEM_CHECKED, [this](wxTreeListEvent& e) {
            wxTreeListItem id = e.GetItem();
            auto* fd = id.IsOk() ? dynamic_cast<TreeFolderData*>(photo_tree->GetItemData(id)) : nullptr;
            if (!fd) return;
            bool checked = photo_tree->GetCheckedState(id) == wxCHK_CHECKED;
            if (checked) hidden_folders.erase(fd->rel_path); else hidden_folders.insert(fd->rel_path);
            std::function<void(wxTreeListItem)> walk = [&](wxTreeListItem node) {
                wxTreeListItem ch = photo_tree->GetFirstChild(node);
                while (ch.IsOk()) {
                    if (auto* cfd = dynamic_cast<TreeFolderData*>(photo_tree->GetItemData(ch))) {
                        if (checked) hidden_folders.erase(cfd->rel_path); else hidden_folders.insert(cfd->rel_path);
                        photo_tree->CheckItem(ch, checked ? wxCHK_CHECKED : wxCHK_UNCHECKED);
                    }
                    walk(ch);
                    ch = photo_tree->GetNextSibling(ch);
                }
            };
            walk(id);
            update_map_photos();
        });
        auto show_ctx_menu = [this](wxWindow* anchor) {
            auto idxs = get_selected_photo_indices(); if (idxs.empty()) return;
            std::vector<int> pids; for (int i : idxs) pids.push_back(all_photos[i].id);
            std::string first_path = all_photos[idxs[0]].original_path;
            wxMenu m;
            m.Append(1, wxString::FromUTF8("Открыть в папке"));
            m.Append(2, wxString::FromUTF8("Открыть оригинал"));
            m.AppendSeparator();
            m.Append(3, wxString::Format(wxString::FromUTF8("Убрать привязку к точке (%zu)"), pids.size()));
            m.Append(4, wxString::Format(wxString::FromUTF8("Изменить теги (%zu)..."), pids.size()));
            if (!hidden_folders.empty()) m.Append(5, wxString::FromUTF8("Показать все папки на карте"));
            m.Bind(wxEVT_MENU, [this, first_path, pids](wxCommandEvent& ev) {
                if (ev.GetId() == 1) reveal_in_file_manager(first_path);
                else if (ev.GetId() == 2) wxLaunchDefaultBrowser(path_to_file_uri(u8_to_path(first_path)));
                else if (ev.GetId() == 3) {
                    if (!confirm_folder_action(pids.size())) return;
                    std::thread([this, pids]() { for (int id : pids) backend.clear_photo_location(id); wxTheApp->CallAfter([this]() { status_lbl->SetLabel(wxString::FromUTF8("Привязка удалена")); reload_photos(); export_meta_async(); }); }).detach();
                }
                else if (ev.GetId() == 4) {
                    if (!confirm_folder_action(pids.size())) return;
                    bool single = pids.size() == 1;
                    std::string cur_tags;
                    if (single)
                        for (const auto& ph : all_photos) if (ph.id == pids[0]) { cur_tags = ph.tags; break; }
                    wxTextEntryDialog td(this, wxString::FromUTF8(single ? "Введите теги через запятую:" : "Введите теги через запятую (будут добавлены к существующим):"), wxString::FromUTF8("Изменить теги"), safe_wx(cur_tags));
                    if (td.ShowModal() == wxID_OK) {
                        std::string raw = std::string(td.GetValue().utf8_str());
                        std::thread([this, pids, single, raw]() {
                            std::vector<std::pair<int, std::string>> results;
                            for (int pid : pids)
                                results.emplace_back(pid, single ? backend.set_photo_tags(pid, raw) : backend.add_photo_tags(pid, raw));
                            wxTheApp->CallAfter([this, results = std::move(results)]() {
                                for (const auto& [pid, tags] : results)
                                    for (auto& ph : all_photos) if (ph.id == pid) ph.tags = tags;
                                apply_year_filter();
                                status_lbl->SetLabel(wxString::FromUTF8("Теги сохранены"));
                                export_meta_async();
                            });
                        }).detach();
                    }
                }
                else if (ev.GetId() == 5) {
                    hidden_folders.clear();
                    rebuild_photo_tree();
                    update_map_photos();
                }
            });
            anchor->PopupMenu(&m);
        };
        photo_list->Bind(wxEVT_CONTEXT_MENU, [this, show_ctx_menu](wxContextMenuEvent&) { show_ctx_menu(photo_list); });
        photo_tree->Bind(wxEVT_TREELIST_ITEM_CONTEXT_MENU, [this, show_ctx_menu](wxTreeListEvent&) { show_ctx_menu(photo_tree); });

        btn_set_year->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            auto idxs = get_selected_photo_indices(); if (idxs.empty()) return;
            std::vector<int> pids; for (int i : idxs) pids.push_back(all_photos[i].id);
            int yr = year_spin->GetValue();
            if (!confirm_folder_action(pids.size())) return;
            std::thread([this, pids = std::move(pids), yr]() {
                for (int pid : pids) backend.set_photo_year(pid, yr);
                wxTheApp->CallAfter([this]() { status_lbl->SetLabel(wxString::FromUTF8("Год обновлён")); reload_photos(); export_meta_async(); });
            }).detach();
        });
        auto rot_sel = [this](int deg) {
            auto idxs = get_selected_photo_indices(); if (idxs.empty()) return;
            std::vector<int> pids; for (int i : idxs) pids.push_back(all_photos[i].id);
            if (!confirm_folder_action(pids.size())) return;
            std::thread([this, pids = std::move(pids), deg]() {
                for (int pid : pids) backend.rotate_photo(pid, deg);
                wxTheApp->CallAfter([this]() { map_panel->ClearPinCache(); update_thumb_strip(); status_lbl->SetLabel(wxString::FromUTF8("Фото повёрнуто")); export_meta_async(); });
            }).detach();
        };
        btn_rot_l->Bind(wxEVT_BUTTON, [rot_sel](wxCommandEvent&) { rot_sel(-90); });
        btn_rot_r->Bind(wxEVT_BUTTON, [rot_sel](wxCommandEvent&) { rot_sel(90); });

        btn_dir->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            wxDirDialog dlg(this, wxString::FromUTF8("Выберите папку с фотографиями"), safe_wx(saved_folder));
            if (dlg.ShowModal() == wxID_OK) run_index_folder(std::string(dlg.GetPath().utf8_str()));
        });
        btn_rescan->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            if (saved_folder.empty()) status_lbl->SetLabel(wxString::FromUTF8("Сначала выберите папку с фото"));
            else run_index_folder(saved_folder);
        });
        btn_bind->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            auto idxs = get_selected_photo_indices();
            if (idxs.empty()) { status_lbl->SetLabel(wxString::FromUTF8("Выберите фото в списке")); return; }
            if (!has_picked) { status_lbl->SetLabel(wxString::FromUTF8("Сначала кликните место на карте")); return; }
            std::vector<int> pids; for (int i : idxs) pids.push_back(all_photos[i].id);
            if (!confirm_folder_action(pids.size())) return;
            double lat = picked_lat, lon = picked_lon;
            std::thread([this, pids = std::move(pids), lat, lon]() {
                for (int pid : pids) backend.set_photo_location(pid, lat, lon);
                wxTheApp->CallAfter([this]() { reload_photos(); export_meta_async(); });
            }).detach();
        });

        btn_del->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            int idx = dl_list->GetSelection(); if (idx == wxNOT_FOUND) return;
            std::string code = dl_codes[idx];
            std::thread([this, code]() {
                backend.delete_region(code);
                wxTheApp->CallAfter([this]() { reload_downloaded(); map_panel->ClearTileCache(); });
            }).detach();
        });
        Bind(wxEVT_TIMER, [this](wxTimerEvent&) {
            auto st = backend.get_progress();
            gauge->Show(st.active);
            if (st.active) {
                was_progress_active = true; progress_message_shown = false; gauge->SetValue(st.percent);
                char b[32]; snprintf(b, sizeof(b), " - %d%%", st.percent);
                status_lbl->SetLabel(safe_wx(st.stage) + wxString::FromUTF8(b));
            } else if (!progress_message_shown) {
                progress_message_shown = true;
                const wxString msg = st.stage.empty() ? wxString::FromUTF8("Готово") : safe_wx(st.stage);
                was_progress_active = false; status_lbl->SetLabel(msg);
                reload_downloaded();
            }
            left_panel->Layout();
        }, timer.GetId());
        timer.Start(350);
        reload_photos(); reload_downloaded();
    }

    void apply_year_filter() {
        if (in_apply_filter) return;
        in_apply_filter = true;
        int yf = y_from->GetValue(), yt = y_to->GetValue();
        int first_sel_row = -1;
        std::set<int> sel_ids; for (int idx : get_selected_photo_indices()) sel_ids.insert(all_photos[idx].id);
        std::vector<wxString> qtags;
        if (tag_search) {
            wxString qs = tag_search->GetValue().Lower();
            wxString cur;
            for (size_t i = 0; i <= qs.size(); ++i) {
                wxChar c = i < qs.size() ? qs[i] : wxChar(',');
                if (c == wxChar(',')) {
                    cur.Trim(true); cur.Trim(false);
                    if (!cur.empty()) qtags.push_back(cur);
                    cur.clear();
                } else cur += c;
            }
        }
        photo_list->Freeze(); photo_list->Clear(); shown_photo_idxs.clear();
        std::vector<PhotoItem> vis;
        for (int i = 0; i < int(all_photos.size()); ++i) {
            const auto& p = all_photos[i];
            if (!(p.year == 0 || (p.year >= yf && p.year <= yt))) continue;
            if (!qtags.empty()) {
                wxString pt = safe_wx(p.tags).Lower();
                bool ok = true;
                for (const auto& t : qtags) if (pt.Find(t) == wxNOT_FOUND) { ok = false; break; }
                if (!ok) continue;
            }
            shown_photo_idxs.push_back(i);
            if (p.has_loc && !is_photo_hidden(p)) vis.push_back(p);
        }
        int smode = sort_choice ? sort_choice->GetSelection() : 0;
        std::sort(shown_photo_idxs.begin(), shown_photo_idxs.end(), [&](int a, int b) {
            const auto& pa = all_photos[a];
            const auto& pb = all_photos[b];
            if (smode == 0) { if (pa.year != pb.year) return pa.year > pb.year; return pa.name < pb.name; }
            if (smode == 1) {
                int ya = pa.year ? pa.year : 9999, yb = pb.year ? pb.year : 9999;
                if (ya != yb) return ya < yb;
                return pa.name < pb.name;
            }
            if (smode == 2) return pa.name < pb.name;
            return pa.name > pb.name;
        });
        for (int idx : shown_photo_idxs) {
            const auto& p = all_photos[idx];
            std::string y_str = (p.year > 0) ? std::to_string(p.year) : "?";
            int row = photo_list->Append(safe_wx((p.has_loc ? "[GPS] " : "[нет места] ") + p.name + " (" + y_str + ")"));
            if (sel_ids.count(p.id)) { photo_list->SetSelection(row); if (first_sel_row < 0) first_sel_row = row; }
        }
        if (tree_view_active()) rebuild_photo_tree();
        photo_list->Thaw(); in_apply_filter = false;
        if (first_sel_row >= 0) photo_list->EnsureVisible(first_sel_row);
        update_thumb_strip(); map_panel->SetPhotos(std::move(vis));
    }
    void reload_photos() {
        bool unp = chk_unplaced->GetValue(); std::string fld = saved_folder;
        std::thread([this, unp, fld]() {
            auto pts = backend.list_photos(unp, fld);
            wxTheApp->CallAfter([this, pts = std::move(pts)]() mutable { all_photos = std::move(pts); apply_year_filter(); });
        }).detach();
    }
    void reload_downloaded() {
        auto items = backend.list_downloaded_regions();
        dl_codes.clear(); dl_list->Clear();
        for (const auto& it : items) {
            dl_codes.push_back(it.code);
            double mb = double(it.size_bytes) / 1048576.0, cmb = double(it.contours_size_bytes) / 1048576.0;
            char buf[256];
            if (cmb > 0) snprintf(buf, sizeof(buf), "%s [%.1f МБ + %.0f МБ выс.]", it.name.c_str(), mb, cmb);
            else snprintf(buf, sizeof(buf), "%s [%.1f МБ]", it.name.c_str(), mb);
            dl_list->Append(safe_wx(buf));
        }
    }
};

class PhotoMapApp : public wxApp {
    std::unique_ptr<LocalBackend> be;
public:
    bool OnInit() override {
        wxInitAllImageHandlers(); curl_global_init(CURL_GLOBAL_ALL); tvg::Initializer::init(4);
        be = std::make_unique<LocalBackend>(detect_app_root());
        (new MainFrame(*be))->Show(true);
        return true;
    }
    int OnExit() override { be.reset(); tvg::Initializer::term(); curl_global_cleanup(); return 0; }
};
wxIMPLEMENT_APP(PhotoMapApp);
