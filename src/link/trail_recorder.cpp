#include "include/link/trail_recorder.h"
#include "include/fill_fields.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <ctime>
#include <exception>
#include <utility>

#include <png.h>
#include <spdlog/spdlog.h>

namespace fairyfly::link::trail {

using json = nlohmann::json;
namespace proto = ffy::proto;

// ---- the field list -------------------------------------------------------------------------------------------------

namespace {
bool window_type(const std::string& type) {
    return type == "GuiMainWindow" || type == "GuiModalWindow" || type == "GuiFrameWindow";
}

/// Menu bars and their entries: SAP answers the geometry of a closed menu entry with -1 (Field::not_drawn): it is not
/// on the screenshot (SU01's "Change Password"). One with a position is blurred like any field (SAP can fill a caption
/// from a program field), one whose geometry could not be read drops the shot, so menus stay in must_blur.
bool menu_type(const std::string& type) {
    return type == "GuiMenubar" || type == "GuiMenu" || type == "GuiContextMenu";
}
}  // namespace

bool is_password(const Field& f) {
    if (f.type == "GuiPasswordField") return true;
    if (proto::password_field(f.id, f.label) || proto::password_field(f.name, f.tooltip)) return true;
    for (const auto& c : f.columns)
        if (proto::password_field(c, "")) return true;
    return false;
}

bool is_bank(const Field& f) {
    if (proto::bank_field(f.id, f.label) || proto::bank_field(f.name, f.tooltip)) return true;
    for (const auto& c : f.columns)
        if (proto::bank_field(c, "")) return true;
    return false;
}

bool must_blur(const Field& f, bool blur) {
    if (window_type(f.type)) return false;  // the window itself: its children decide
    return f.opaque || is_password(f) || (blur && is_bank(f));
}

void set_geometry(Field& f, std::optional<int> x, std::optional<int> y, std::optional<int> width,
                  std::optional<int> height) {
    f.rect.reset();
    f.not_drawn = x == -1 && y == -1 && width == -1 && height == -1;
    if (x && y && width && height && *width > 0 && *height > 0) f.rect = Rect{*x, *y, *width, *height};
}

std::string relative_id(const std::string& id) {
    if (id.rfind("@main", 0) == 0) return "wnd[0]" + id.substr(5);   // @main/usr/... is the main window
    auto i = id.find("wnd[");
    return i == std::string::npos ? id : id.substr(i);
}

// ---- blurring -------------------------------------------------------------------------------------------------------

BlurPlan plan_blur(const ScreenState& screen, int image_width, int image_height, bool blur) {
    BlurPlan plan;
    auto drop = [&](const char* why) {
        plan.drop = true;
        plan.reason = why;
        plan.rects.clear();
        plan.blurred = 0;
        return plan;
    };
    if (!screen.complete) return drop("the screen's elements could not be read");
    if (image_width <= 0 || image_height <= 0) return drop("empty image");
    std::vector<const Field*> sensitive;
    for (const auto& f : screen.fields) {
        const bool closed_menu = menu_type(f.type) && f.not_drawn;  // SAP says it is not on the screen
        if (must_blur(f, blur) && !closed_menu) sensitive.push_back(&f);
    }
    if (sensitive.empty()) return plan;
    if (!screen.window || screen.window->empty()) return drop("the window's position is unknown");
    const Rect& w = *screen.window;
    const double sx = double(image_width) / w.width, sy = double(image_height) / w.height;
    if (sx < 0.5 || sx > 4.0 || std::abs(w.height * sx - image_height) > kAspectTolerancePx)
        return drop("the image does not match the window's size");
    for (const Field* f : sensitive) {
        if (!f->rect || f->rect->empty()) return drop("a password or bank field's position is unknown");
        const Rect& r = *f->rect;
        int x0 = int(std::floor((r.x - w.x) * sx)) - kBlurPadding;
        int y0 = int(std::floor((r.y - w.y) * sy)) - kBlurPadding;
        int x1 = int(std::ceil((r.x + r.width - w.x) * sx)) + kBlurPadding;
        int y1 = int(std::ceil((r.y + r.height - w.y) * sy)) + kBlurPadding;
        x0 = std::max(x0, 0);
        y0 = std::max(y0, 0);
        x1 = std::min(x1, image_width);
        y1 = std::min(y1, image_height);
        if (x1 <= x0 || y1 <= y0) {
            // not on the screenshot: only acceptable when it lies outside the window on the screen as well (scrolled
            // away); otherwise the mapping is wrong and nothing can be trusted
            const bool outside = r.x + r.width <= w.x || r.y + r.height <= w.y || r.x >= w.x + w.width || r.y >= w.y + w.height;
            if (!outside) return drop("a password or bank field could not be mapped onto the screenshot");
            continue;
        }
        plan.rects.push_back({x0, y0, x1 - x0, y1 - y0});
        plan.blurred++;
    }
    return plan;
}

void fill_rects(Image& image, const std::vector<Rect>& rects) {
    if (!image.valid()) return;
    for (const auto& r : rects) {
        const int x0 = std::clamp(r.x, 0, image.width), x1 = std::clamp(r.x + r.width, 0, image.width);
        const int y0 = std::clamp(r.y, 0, image.height), y1 = std::clamp(r.y + r.height, 0, image.height);
        for (int y = y0; y < y1; y++) {
            std::uint8_t* p = image.rgb.data() + (size_t(y) * size_t(image.width) + size_t(x0)) * 3;
            for (int x = x0; x < x1; x++, p += 3) {
                p[0] = 0x60;
                p[1] = 0x60;
                p[2] = 0x60;
            }
        }
    }
}

Image scale_to_width(const Image& in, int width) {
    if (!in.valid() || width <= 0 || width >= in.width) return in;
    Image out;
    out.width = width;
    out.height = std::max(1, int(std::lround(double(in.height) * width / in.width)));
    out.rgb.resize(size_t(out.width) * size_t(out.height) * 3);
    for (int y = 0; y < out.height; y++) {
        const int sy0 = int(int64_t(y) * in.height / out.height);
        const int sy1 = std::max(sy0 + 1, int(int64_t(y + 1) * in.height / out.height));
        for (int x = 0; x < out.width; x++) {
            const int sx0 = int(int64_t(x) * in.width / out.width);
            const int sx1 = std::max(sx0 + 1, int(int64_t(x + 1) * in.width / out.width));
            unsigned long sum[3] = {0, 0, 0};
            for (int yy = sy0; yy < sy1; yy++) {
                const std::uint8_t* p = in.rgb.data() + (size_t(yy) * size_t(in.width) + size_t(sx0)) * 3;
                for (int xx = sx0; xx < sx1; xx++, p += 3) {
                    sum[0] += p[0];
                    sum[1] += p[1];
                    sum[2] += p[2];
                }
            }
            const unsigned long n = (unsigned long)(sy1 - sy0) * (unsigned long)(sx1 - sx0);
            std::uint8_t* q = out.rgb.data() + (size_t(y) * size_t(out.width) + size_t(x)) * 3;
            for (int c = 0; c < 3; c++) q[c] = std::uint8_t((sum[c] + n / 2) / n);
        }
    }
    return out;
}

// ---- PNG ------------------------------------------------------------------------------------------------------------

std::optional<Image> decode_png(const std::string& bytes) {
    if (bytes.size() < 8 || bytes.compare(0, 8, std::string("\x89PNG\r\n\x1a\n", 8)) != 0) return std::nullopt;
    png_image img{};
    img.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&img, bytes.data(), bytes.size())) {
        png_image_free(&img);
        return std::nullopt;
    }
    if (img.width == 0 || img.height == 0 || img.width > 8192 || img.height > 8192) {
        png_image_free(&img);
        return std::nullopt;
    }
    img.format = PNG_FORMAT_RGB;
    Image out;
    out.width = int(img.width);
    out.height = int(img.height);
    out.rgb.resize(PNG_IMAGE_SIZE(img));
    if (!png_image_finish_read(&img, nullptr, out.rgb.data(), 0, nullptr)) {
        png_image_free(&img);
        return std::nullopt;
    }
    png_image_free(&img);
    if (!out.valid()) return std::nullopt;
    return out;
}

std::string encode_png(const Image& image) {
    if (!image.valid()) return {};
    png_image img{};
    img.version = PNG_IMAGE_VERSION;
    img.width = png_uint_32(image.width);
    img.height = png_uint_32(image.height);
    img.format = PNG_FORMAT_RGB;
    png_alloc_size_t size = 0;
    if (!png_image_write_to_memory(&img, nullptr, &size, 0, image.rgb.data(), 0, nullptr) || size == 0) {
        png_image_free(&img);
        return {};
    }
    std::string out(size, '\0');
    if (!png_image_write_to_memory(&img, out.data(), &size, 0, image.rgb.data(), 0, nullptr)) {
        png_image_free(&img);
        return {};
    }
    png_image_free(&img);
    out.resize(size);
    return out;
}

std::optional<Shot> make_shot(const std::string& raw_png, const ScreenState& screen, bool blur, std::string* why, size_t max_bytes) {
    auto fail = [&](const std::string& reason) -> std::optional<Shot> {
        if (why) *why = reason;
        return std::nullopt;
    };
    if (raw_png.empty()) return fail("no screenshot");
    auto img = decode_png(raw_png);
    if (!img) return fail("the screenshot is not a readable PNG");
    const BlurPlan plan = plan_blur(screen, img->width, img->height, blur);
    if (plan.drop) return fail(plan.reason);
    fill_rects(*img, plan.rects);  // before scaling: nothing of a sensitive field survives into the smaller image
    int width = std::min(img->width, kMaxShotWidth);
    for (int attempt = 0; attempt < 6; attempt++) {
        std::string png = encode_png(scale_to_width(*img, width));
        if (png.empty()) return fail("PNG encoding failed");
        if (png.size() <= max_bytes) return Shot{std::move(png), plan.blurred};
        width = width * 3 / 4;
        if (width < 320) break;
    }
    return fail("the screenshot is too large");
}

// ---- field changes and descriptions ---------------------------------------------------------------------------------

std::string masked_value(const Field& f, const std::string& value, bool blur) {
    if (is_password(f) || (blur && is_bank(f))) return proto::kMasked;
    return value;
}

std::vector<ffy::link::FieldChange> diff_fields(const ScreenState& before, const ScreenState& after, bool blur) {
    std::vector<ffy::link::FieldChange> out;
    if (!before.complete || !after.complete) return out;
    std::map<std::string, const Field*> old;
    for (const auto& f : before.fields)
        if (f.input) old.emplace(f.id, &f);
    for (const auto& f : after.fields) {
        if (!f.input) continue;
        auto i = old.find(f.id);
        if (i == old.end() || i->second->value == f.value) continue;
        if (is_password(f) || is_password(*i->second)) continue;  // its Text is never read: no change to report
        if (out.size() >= proto::kStepMaxChanges) break;
        // masked when either state says sensitive (a label can appear or change with the screen)
        const bool mask = blur && (is_bank(f) || is_bank(*i->second));
        out.push_back({f.id, f.label.empty() ? i->second->label : f.label, mask ? std::string(proto::kMasked) : i->second->value,
                       mask ? std::string(proto::kMasked) : f.value});
    }
    return out;
}

namespace {
std::string leaf(const std::string& id) {
    auto slash = id.rfind('/');
    return slash == std::string::npos ? id : id.substr(slash + 1);
}
const Field* find_field(const ScreenState* s, const std::string& id) {
    if (!s || id.empty()) return nullptr;
    for (const auto& f : s->fields)
        if (f.id == id) return &f;
    // "@active/usr/..." and ids the caller wrote without the window
    for (const auto& f : s->fields)
        if (f.id.size() > id.size() && f.id.compare(f.id.size() - id.size(), id.size(), id) == 0) return &f;
    if (id.rfind("@active", 0) == 0) {
        const std::string rest = id.substr(7);
        for (const auto& f : s->fields)
            if (f.id.size() >= rest.size() && f.id.compare(f.id.size() - rest.size(), rest.size(), rest) == 0) return &f;
    }
    return nullptr;
}
std::string quoted(const std::string& s) { return "\"" + s + "\""; }
std::string name_of(const ffy::link::FieldChange& c) { return c.label.empty() ? leaf(c.field) : c.label; }
/// "A", "A and B", "A, B and C", "A, B, C and 2 more"
std::string list_words(const std::vector<std::string>& names) {
    std::string out;
    const size_t shown = std::min<size_t>(names.size(), 3);
    for (size_t i = 0; i < shown; i++) {
        if (i > 0) out += i + 1 == shown && names.size() == shown ? " and " : ", ";
        out += names[i];
    }
    if (names.size() > shown) out += " and " + std::to_string(names.size() - shown) + " more";
    return out;
}
std::string list_names(const std::vector<ffy::link::FieldChange>& changes) {
    std::vector<std::string> names;
    for (const auto& c : changes) names.push_back(name_of(c));
    return list_words(names);
}
std::string str_arg(const json& args, const char* key) {
    return args.is_object() && args.contains(key) && args[key].is_string() ? args[key].get<std::string>() : std::string();
}
/// What a button or menu entry says; never the content of an input field.
std::string element_name(const ScreenState* s, const std::string& id) {
    const Field* f = find_field(s, id);
    if (!f) return leaf(id);
    if (!f->label.empty()) return f->label;
    const bool caption = f->type == "GuiButton" || f->type == "GuiTab" || f->type == "GuiMenu" || f->type == "GuiCheckBox" ||
                         f->type == "GuiRadioButton";
    if (caption && !f->value.empty() && !must_blur(*f, true)) return f->value;
    if (!f->tooltip.empty()) return f->tooltip;
    return leaf(id);
}
}  // namespace

std::string describe(const std::string& tool, const json& args, const ScreenState* before, const ScreenState* after,
                     const std::vector<ffy::link::FieldChange>& changes, bool failed) {
    const ScreenState* now = after && !after->title.empty() ? after : before;
    const std::string title = now ? now->title : std::string();
    const std::string on = title.empty() ? std::string() : " on " + quoted(title);
    std::string d;
    if (tool == "gui_transaction_start") {
        const std::string code = str_arg(args, "code");
        d = "Opened transaction " + code + (title.empty() ? std::string() : " " + quoted(title));
    } else if (tool == "gui_element_fill") {
        // the fields were on the screen the call started on (then_key may have moved SAP on)
        const ScreenState* where = before && !before->title.empty() ? before : now;
        const std::string on_fields = where && !where->title.empty() ? " on " + quoted(where->title) : std::string();
        if (!changes.empty()) {
            d = "Changed " + list_names(changes) + on_fields;
        } else {
            std::vector<std::string> names;
            for (const auto& t : fill_targets(args)) names.push_back(element_name(before, t.element));
            d = "Filled " + (names.empty() ? std::string("a field") : list_words(names)) + on_fields;
        }
        // the key only when it was pressed: a failed call may have stopped before it (a field refused, a popup)
        const std::string key = failed ? std::string() : str_arg(args, "then_key");
        if (key == "enter") d += ", then pressed Enter";
        else if (key == "f8") d += ", then pressed F8";
    } else if (tool == "gui_element_click") {
        d = "Clicked " + element_name(before, str_arg(args, "element").empty() ? str_arg(args, "id") : str_arg(args, "element")) + on;
    } else if (tool == "gui_key_send") {
        d = "Pressed " + (str_arg(args, "key").empty() ? std::string("a key") : str_arg(args, "key")) + on;
    } else if (tool == "gui_menu_select") {
        d = "Selected menu " + str_arg(args, "path") + on;
    } else if (tool == "gui_popup_close") {
        d = "Closed popup" + (before && !before->title.empty() ? " " + quoted(before->title) : std::string());
    } else if (tool == "gui_screen_read") {
        d = "Read screen" + (title.empty() ? std::string() : " " + quoted(title));
    } else if (tool == "gui_screen_capture") {
        d = "Took a screenshot" + on;
    } else {
        std::string what = tool.rfind("gui_", 0) == 0 ? tool.substr(4) : tool;
        std::replace(what.begin(), what.end(), '_', ' ');
        if (!what.empty()) what[0] = char(std::toupper(static_cast<unsigned char>(what[0])));
        d = what + on;
        if (!changes.empty()) d += ", changed " + list_names(changes);
    }
    if (failed) d += " (failed)";
    return d;
}

// ---- the notice -----------------------------------------------------------------------------------------------------

std::string notice_line(const proto::TrailPolicy& p) {
    if (!p.on) return "Audit trail off: the steps assistants take on this desktop are no longer recorded";
    std::string s = "Audit trail ON: your administrator records the steps assistants take on this desktop, ";
    s += p.mode == "changes" ? "with screenshots of the steps that change SAP" : "with screenshots";
    s += " (kept " + std::to_string(p.retention_days) + " days)";
    if (!p.blur) s += "; bank fields are not blurred";
    return s;
}

std::string status_text(const json& trail) {
    const auto p = proto::TrailPolicy::from_json(trail);
    if (!p.on) return "off";
    std::string s = "on";
    if (p.since > 0) {
        std::time_t t = std::time_t(p.since);
        std::tm tm{};
#ifdef _WIN32
        gmtime_s(&tm, &t);
#else
        gmtime_r(&t, &tm);
#endif
        char buf[16];
        std::strftime(buf, sizeof buf, "%Y-%m-%d", &tm);
        s += std::string(" since ") + buf;
    }
    s += std::string(" (screenshots: ") + (p.mode == "changes" ? "only for changes" : "every step") + "; kept " + std::to_string(p.retention_days) +
         " days; blurring " + (p.blur ? "on" : "off") + ")";
    return s;
}

// ---- the recorder ---------------------------------------------------------------------------------------------------

std::optional<FillTarget> fill_target(const json& args) {
    if (!args.is_object()) return std::nullopt;
    FillTarget t;
    for (auto k : {"element", "id", "element_id"})
        if (args.contains(k) && args[k].is_string() && !args[k].get<std::string>().empty()) {
            t.element = args[k].get<std::string>();
            break;
        }
    if (t.element.empty()) return std::nullopt;
    if (args.contains("row") && args["row"].is_number_integer()) t.row = args["row"].get<int>();
    if (args.contains("column") && args["column"].is_string()) t.column = args["column"].get<std::string>();
    const bool checkbox = args.contains("checkbox") && args["checkbox"].is_boolean() && args["checkbox"].get<bool>();
    const bool clear = args.contains("clear") && args["clear"].is_boolean() && args["clear"].get<bool>();
    if (!checkbox) {
        if (clear) t.value = std::string();
        else if (args.contains("value") && args["value"].is_string()) t.value = args["value"].get<std::string>();
    }
    return t;
}

std::vector<FillTarget> fill_targets(const json& args) {
    std::vector<FillTarget> out;
    if (!args.is_object()) return out;
    const auto fields = args.find("fields");
    if (fields == args.end() || !fields->is_array()) {
        if (auto t = fill_target(args)) out.push_back(std::move(*t));
        return out;
    }
    for (const auto& entry : *fields) {
        if (out.size() >= sap::kMaxFillFields) break;
        std::string why;
        auto f = sap::parse_fill_field(entry, why, sap::kMaxFillListRow);
        if (!f) continue;
        FillTarget t;
        t.element = f->element;
        t.row = f->row;
        t.column = f->column;
        if (!f->checkbox) t.value = f->clear ? std::string() : f->value;
        out.push_back(std::move(t));
    }
    return out;
}

std::vector<FillTarget> step_fill_targets(const std::string& tool, const json& args) {
    if (tool == "gui_element_fill") return fill_targets(args);
    std::vector<FillTarget> out;
    if (tool != "gui_batch" || !args.is_object() || !args.contains("items") || !args["items"].is_array()) return out;
    for (const auto& item : args["items"]) {
        if (!item.is_object() || item.value("tool", std::string()) != "gui_element_fill") continue;
        if (item.contains("ref")) continue;   // its field is bound at run time: unknown here
        if (!item.contains("arguments") || !item["arguments"].is_object()) continue;
        for (auto& t : fill_targets(item["arguments"])) {
            if (out.size() >= sap::kMaxFillFields) return out;
            out.push_back(std::move(t));
        }
    }
    return out;
}

TrailRecorder::TrailRecorder(RecorderOptions options) : o_(std::move(options)) {}

void TrailRecorder::policy(const proto::TrailPolicy& p) {
    {
        std::lock_guard<std::mutex> l(mu_);
        policy_ = p;
        if (!p.on) pending_.clear();
    }
    if (o_.on_policy) o_.on_policy(p);
}

proto::TrailPolicy TrailRecorder::current_policy() const {
    std::lock_guard<std::mutex> l(mu_);
    return policy_;
}

void TrailRecorder::set_change_tools(std::set<std::string> tools) {
    std::lock_guard<std::mutex> l(mu_);
    change_tools_ = std::move(tools);
}

bool TrailRecorder::changes_sap(const std::string& tool) const {
    if (tool == "gui_element_fill") return true;
    std::lock_guard<std::mutex> l(mu_);
    return change_tools_.count(tool) > 0;
}

namespace {
/// At most `n` bytes of `s`, never splitting a UTF-8 sequence (the record is JSON: it must stay valid UTF-8).
std::string cut_utf8(const std::string& s, size_t n) {
    if (s.size() <= n) return s;
    size_t end = n;
    while (end > 0 && (static_cast<unsigned char>(s[end]) & 0xC0) == 0x80) end--;
    return s.substr(0, end);
}
}  // namespace

json screen_json(const ScreenIdentity& id) {
    if (!id.known) return nullptr;
    // SAP GUI reports the screen number as an integer; SAP writes dynpros with four digits (0014)
    std::string dynpro = cut_utf8(id.dynpro, 10);
    if (!dynpro.empty() && dynpro.size() < 4 && dynpro.find_first_not_of("0123456789") == std::string::npos)
        dynpro.insert(0, 4 - dynpro.size(), '0');
    return {{"tcode", cut_utf8(id.transaction, 40)}, {"program", cut_utf8(id.program, 40)}, {"dynpro", dynpro},
            {"title", cut_utf8(id.title, 200)}, {"popup", !id.window_id.empty() && id.window_id != "wnd[0]"}};
}

ScreenIdentity TrailRecorder::identity() {
    if (!o_.source || !o_.run_on_main) return {};
    auto out = std::make_shared<ScreenIdentity>();
    auto source = o_.source;
    const bool ran = o_.run_on_main([out, source] {
        try {
            *out = source->identity();
        } catch (...) {
            *out = ScreenIdentity{};
        }
    });
    return ran ? *out : ScreenIdentity{};
}

std::optional<TrailRecorder::Snapshot> TrailRecorder::snapshot(const ffy::link::StepRequest& s, bool shot) {
    if (!o_.source || !o_.run_on_main) return std::nullopt;
    auto out = std::make_shared<Snapshot>();
    auto source = o_.source;
    const bool blur = s.blur;
    const std::vector<FillTarget> targets = step_fill_targets(s.tool, s.args);
    const bool ran = o_.run_on_main([out, source, blur, shot, targets] {
        try {
            out->state = source->state([shot, blur](const Field& f) { return shot && must_blur(f, blur); });
            try {  // after state(), which waited for a busy session
                out->identity = source->identity();
            } catch (...) {
                out->identity = ScreenIdentity{};
            }
            if (shot) out->raw_png = source->capture_png(out->state.window_id);
            if (out->state.complete) {
                for (const auto& target : targets) {
                    std::optional<std::string> v;
                    std::string id = relative_id(target.element);
                    if (id.rfind("@active", 0) == 0 && !out->state.window_id.empty()) id = out->state.window_id + id.substr(7);
                    // only a field found on the screen: its label decides the masking (and a password is never read)
                    const Field* f = find_field(&out->state, id);
                    if (f && is_password(*f)) v = std::string();
                    else if (f) v = source->value(f->id, target.row, target.column);
                    out->target_values.push_back(std::move(v));
                }
            }
        } catch (const std::exception& e) {
            spdlog::warn("audit trail: reading the screen failed: {}", e.what());
        } catch (...) {
            spdlog::warn("audit trail: reading the screen failed");
        }
    });
    if (!ran) {
        spdlog::warn("audit trail: the screen could not be read in time");
        return std::nullopt;
    }
    return std::move(*out);
}

void TrailRecorder::before(const ffy::link::StepRequest& s) {
    try {
        Pending p;
        if (!s.shots && !changes_sap(s.tool)) {
            // nothing to compare against (after() describes it); only the screen it starts on (step record v2)
            p.identity = identity();
            if (!p.identity.known) return;
            std::lock_guard<std::mutex> l(mu_);
            if (pending_.size() >= 16) pending_.clear();  // steps whose after() never came
            pending_[s.request_id] = std::move(p);
            return;
        }
        auto snap = snapshot(s, s.shots);
        if (!snap) return;
        p.identity = std::move(snap->identity);
        p.snapshot = true;
        p.state = std::move(snap->state);
        p.target_values = std::move(snap->target_values);
        if (s.shots) {
            std::string why;
            p.shot = make_shot(snap->raw_png, p.state, s.blur, &why);
            if (!p.shot) spdlog::info("audit trail: no before screenshot for {}: {}", s.tool, why);
        }
        snap->raw_png.clear();
        std::lock_guard<std::mutex> l(mu_);
        if (pending_.size() >= 16) pending_.clear();  // steps whose after() never came
        pending_[s.request_id] = std::move(p);
    } catch (const std::exception& e) {
        spdlog::warn("audit trail: before {} failed: {}", s.tool, e.what());
    }
}

ffy::link::StepRecord TrailRecorder::after(const ffy::link::StepRequest& s, const json& result) {
    ffy::link::StepRecord rec;
    const bool failed = result.is_object() && result.contains("isError") && result["isError"].is_boolean() && result["isError"].get<bool>();
    std::optional<Pending> before;
    ScreenIdentity before_screen;
    {
        std::lock_guard<std::mutex> l(mu_);
        if (auto i = pending_.find(s.request_id); i != pending_.end()) {
            before_screen = i->second.identity;
            if (i->second.snapshot) before = std::move(i->second);  // otherwise only the screen it started on
            pending_.erase(i);
        }
    }
    std::optional<Snapshot> now;
    try {
        now = snapshot(s, s.shots);
        if (s.shots && before && before->shot) {
            rec.shots.push_back({"before", "image/png", std::move(before->shot->png)});
            rec.blurred += before->shot->blurred;
        }
        if (s.shots && now) {
            std::string why;
            auto shot = make_shot(now->raw_png, now->state, s.blur, &why);
            now->raw_png.clear();
            if (shot) {
                rec.shots.push_back({"after", "image/png", std::move(shot->png)});
                rec.blurred += shot->blurred;
            } else {
                spdlog::info("audit trail: no after screenshot for {}: {}", s.tool, why);
            }
        }
        if (changes_sap(s.tool) && before && now) {
            // one decision per step: SAP still shows the screen the call started on (read the fields from it), it moved
            // on to another main screen (the values the call entered are what SAP took), or it is unknown (a popup on
            // top that may still cancel, a screen not read completely): then nothing is claimed
            enum class Move { Same, Left, Unknown };
            const bool ids_known = before_screen.known && now->identity.known;
            const bool same = ids_known ? before_screen.window_id == now->identity.window_id &&
                                              before_screen.program == now->identity.program &&
                                              before_screen.dynpro == now->identity.dynpro
                                        : before->state.window_id == now->state.window_id &&
                                              before->state.title == now->state.title &&
                                              before->state.transaction == now->state.transaction;
            const std::string window_after = ids_known ? now->identity.window_id : now->state.window_id;
            const Move move = same ? Move::Same
                              : (!now->state.complete || window_after != "wnd[0]") ? Move::Unknown
                                                                                   : Move::Left;
            // a batch that runs on after a failed item may not have entered every value
            const bool may_claim = !failed && !(s.tool == "gui_batch" && s.args.is_object() && s.args.contains("stop_on_error") &&
                                                s.args["stop_on_error"].is_boolean() && !s.args["stop_on_error"].get<bool>());
            const auto targets = step_fill_targets(s.tool, s.args);
            const auto rtrim = [](std::string v) {   // SAP pads a field's value with blanks ("T000      ")
                while (!v.empty() && (v.back() == ' ' || v.back() == '\t')) v.pop_back();
                return v;
            };
            // "@active/..." is the window that was active before the call; after it may be another one
            const auto resolve = [](const FillTarget& t, const ScreenState& st) {
                std::string id = relative_id(t.element);
                if (id.rfind("@active", 0) == 0 && !st.window_id.empty()) id = st.window_id + id.substr(7);
                return id;
            };
            // a field filled twice: its value before the call and the last value entered
            std::vector<std::string> order;
            std::map<std::string, std::pair<size_t, size_t>> merged;   // key -> (first, last) target index
            for (size_t ti = 0; ti < targets.size() && ti < before->target_values.size(); ++ti) {
                const auto& t = targets[ti];
                std::string key = resolve(t, before->state);
                if (t.row) key += "[" + std::to_string(*t.row) + "," + t.column + "]";
                auto [it, fresh] = merged.try_emplace(key, ti, ti);
                if (fresh) order.push_back(key);
                else it->second.second = ti;
            }
            std::set<std::string> compared;   // fields the target loop judged: diff_fields must not judge them again
            for (const auto& key : order) {
                if (rec.changes.size() >= proto::kStepMaxChanges) break;
                const auto [first, last] = merged[key];
                const FillTarget& t = targets[last];
                const std::optional<std::string>& was = before->target_values[first];
                if (!was) continue;  // not on the screen before: its label and masking are unknown
                std::optional<std::string> is;
                if (move == Move::Same) {
                    if (last < now->target_values.size()) is = now->target_values[last];
                } else if (move == Move::Left && may_claim) {
                    is = t.value;
                }
                const std::string id = resolve(t, before->state);
                const Field* f = find_field(&before->state, id);
                const Field* g = move == Move::Same ? find_field(&now->state, resolve(t, now->state)) : nullptr;
                if (!f) f = g;
                Field target = f ? *f : Field{};
                if (!f) target.id = id;
                std::string field = target.id;
                compared.insert(field);
                if (!is) continue;
                std::string label = target.label.empty() && g ? g->label : target.label;
                Field cell;  // a grid cell: its column names the field
                if (t.row) {
                    field += "[" + std::to_string(*t.row) + "," + t.column + "]";
                    cell.id = field;
                    cell.columns = {t.column};
                    if (label.empty()) label = t.column;
                }
                const Field& subject = t.row ? cell : target;
                // masked when the field is sensitive on either screen (before or after the change)
                const bool pw = is_password(subject) || (!t.row && g && is_password(*g));
                const bool bank = is_bank(subject) || (!t.row && g && is_bank(*g));
                const bool mask = pw || (s.blur && bank);
                // a password is never read: a successful fill of one counts as a change
                if (rtrim(*was) != rtrim(*is) || (pw && may_claim)) {
                    bool dup = false;
                    for (const auto& x : rec.changes) dup = dup || x.field == field;
                    if (!dup)
                        rec.changes.push_back({field, label, mask ? std::string(proto::kMasked) : *was,
                                               mask ? std::string(proto::kMasked) : *is});
                }
            }
            // fields compared by id: only on the same screen (another screen may reuse an id for another field)
            if (move == Move::Same) {
                for (auto& c : diff_fields(before->state, now->state, s.blur)) {
                    if (rec.changes.size() >= proto::kStepMaxChanges) break;
                    if (compared.count(c.field)) continue;
                    bool dup = false;
                    for (const auto& x : rec.changes) dup = dup || x.field == c.field;
                    if (!dup) rec.changes.push_back(std::move(c));
                }
            }
        }
    } catch (const std::exception& e) {
        spdlog::warn("audit trail: after {} failed: {}", s.tool, e.what());
    }
    // step record v2: the screens around the step, as far as SAP GUI told them
    json screen = json::object();
    if (before_screen.known) screen["before"] = screen_json(before_screen);
    if (now && now->identity.known) screen["after"] = screen_json(now->identity);
    if (!screen.empty()) rec.screen = std::move(screen);
    try {
        rec.description = describe(s.tool, s.args, before ? &before->state : nullptr, now ? &now->state : nullptr, rec.changes, failed);
    } catch (const std::exception&) {
        rec.description = s.tool;
    }
    return rec;
}

}  // namespace fairyfly::link::trail
