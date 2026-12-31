#include "app_ui.h"

#include "alarm_app.h"
#include "hanzi_canvas.h"
#include "hanzi_data.h"
#include "hanzi_dict.h"
#include "hanzi_lesson.h"
#include "ideabox_app.h"
#include "ideabox_art.h"
#include "material_symbols.h"
#include "music_app.h"
#include "routine_app.h"
#include "timer_app.h"
#include "ui_manager.h"
#include "ui_theme.h"
#include "weather_app.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <esp_log.h>
#include <lvgl.h>

#ifdef ESP_PLATFORM
#include <esp_heap_caps.h>
#include <cbin_font.h>

#include "application.h"
#include "assets.h"
#include "assets/lang_config.h"
#include "backlight.h"
#include "board.h"
#include "display.h"
#include "lvgl_font.h"
#include "settings.h"
#include "wifi_manager.h"
#else
#include "net/xz_client.h"
#endif

extern "C" {
LV_FONT_DECLARE(font_material_symbols_30_4);
#ifdef ESP_PLATFORM
LV_FONT_DECLARE(BUILTIN_TEXT_FONT);
LV_FONT_DECLARE(font_noto_sans_basic_16_4);
#endif
}

/*
 * 480×480 圆角 AMOLED（2.16" CO5300，DISPLAY_CORNER_INSET = 48）桌面智能设备 UI。
 *
 * 设计与性能原则：
 *   1. 安全区域：顶部状态栏（y=0..40）左右各内缩 48px；底部操作区左右内缩 32~36px
 *      且采用大圆角胶囊，完全避开 48px 物理圆角裁切。
 *   2. 零昂贵软阴影：CONFIG_LV_DRAW_SW_SHADOW_CACHE_SIZE=0 时软件模糊阴影严重拖慢
 *      QSPI 刷新，卡片统一采用暖色层叠底 + 1px 柔和描边，兼顾精致感与高帧率。
 *   3. 零 UAF 弹层：所有弹层（闹钟编辑、天气选城、音乐搜索/软键盘、音量调节、
 *      重配网确认、全局响铃提醒）均为预建隐藏复用，绝不在点击回调中同步删除祖先对象。
 *   4. 零无效重绘：状态栏、时钟、AI 状态、计时器、天气、音乐、汉字均按差异或 revision
 *      增量更新；页面隐藏时暂停呼吸动画与笔顺定时器。
 */
namespace {

constexpr const char* kTag = "AppUi";

/* ---------------- 线程安全本地时间 ---------------- */
bool LocalTimeNow(struct tm& out) {
    const time_t now = std::time(nullptr);
#ifdef _WIN32
    return localtime_s(&out, &now) == 0;
#else
    return localtime_r(&now, &out) != nullptr;
#endif
}

/* 仅当文案变化时更新 label，避免无意义重排与重绘。 */
void SetLabelIfChanged(lv_obj_t* label, const char* text) {
    if (label == nullptr || !lv_obj_is_valid(label) || text == nullptr) {
        return;
    }
    const char* cur = lv_label_get_text(label);
    if (cur != nullptr && std::strcmp(cur, text) == 0) {
        return;
    }
    lv_label_set_text(label, text);
}

/* ---------------- 生命周期页面包装 ---------------- */
class LifecyclePage : public UiPage {
public:
    LifecyclePage(std::string id, std::string title, std::function<void(lv_obj_t*)> create_fn,
                  std::function<void()> on_show, std::function<void()> on_hide)
        : id_(std::move(id)),
          title_(std::move(title)),
          create_fn_(std::move(create_fn)),
          on_show_(std::move(on_show)),
          on_hide_(std::move(on_hide)) {}

    const char* Id() const override { return id_.c_str(); }
    const char* Title() const override { return title_.c_str(); }
    void Create(lv_obj_t* parent) override {
        if (create_fn_) {
            create_fn_(parent);
        }
    }
    void OnShow() override {
        if (on_show_) {
            on_show_();
        }
    }
    void OnHide() override {
        if (on_hide_) {
            on_hide_();
        }
    }

private:
    std::string id_;
    std::string title_;
    std::function<void(lv_obj_t*)> create_fn_;
    std::function<void()> on_show_;
    std::function<void()> on_hide_;
};

/* ---------------- 视觉变量（映射到 ui_theme.h 鼠尾草纸感票据风令牌） ---------------- */
#define C_BG ui_theme::BgBottom()
#define C_SURFACE ui_theme::BgCard()
#define C_SOFTBG ui_theme::BgCardInset()
#define C_LINE ui_theme::BorderCard()
#define C_TEXT ui_theme::TextPrimary()
#define C_SOFT ui_theme::TextPrimary()
#define C_MUTED ui_theme::TextSecondary()
#define C_DIM ui_theme::TextMuted()
#define C_GREEN ui_theme::AccentForest()
#define C_BLUE ui_theme::TileMistFg()
#define C_YELLOW ui_theme::TileButterFg()
#define C_PURPLE ui_theme::TileMintFg()
#define C_ROSE ui_theme::TileEucalyptusFg()
#define C_SALMON ui_theme::AccentApricot()
#define C_DANGER ui_theme::Danger()
#define C_WHITE ui_theme::TextInverse()
#define C_TRACK ui_theme::BorderStrong()
#define C_PAPER ui_theme::BgCard()

#define C_GREEN_SOFT ui_theme::TileSageBg()
#define C_CLAY_SOFT ui_theme::TileApricotBg()
#define C_BLUE_SOFT ui_theme::TileMistBg()
#define C_LILAC_SOFT ui_theme::TileMintBg()
#define C_CARAMEL_SOFT ui_theme::TileButterBg()
#define C_ROSE_SOFT ui_theme::TileEucalyptusBg()
#define C_SLATE_SOFT ui_theme::BgCardInset()

/* ---------------- 字体系统 ---------------- */
const lv_font_t* g_font = nullptr;
const lv_font_t* g_font_lg = nullptr;
const lv_font_t* g_font_sm = nullptr;
AppUi::FontResolver g_font_resolver = nullptr;

/* UI 正文统一使用「标准」16px 档（设置页不提供字号切换）。
 * 保留档位表供后期对局部控件单独调整字号；真机从 assets 加载全量中文字库，
 * 模拟器通过 SetFontResolver 按像素加载 Windows 中文字体。 */
enum class FontSizeLevel { kStandard = 0, kLarge = 1, kExtraLarge = 2, kCount = 3 };
constexpr int kUiBodyFontPx[static_cast<int>(FontSizeLevel::kCount)] = {16, 20, 30};
const int g_font_size_level = static_cast<int>(FontSizeLevel::kStandard);

#ifdef ESP_PLATFORM
constexpr const char* kUiBodyFontFiles[static_cast<int>(FontSizeLevel::kCount)] = {
    "font_noto_sans_common_16_4.bin",
    "font_noto_sans_common_20_4.bin",
    "font_noto_sans_common_30_4.bin",
};
lv_font_t* g_ui_body_fonts[static_cast<int>(FontSizeLevel::kCount)] = {nullptr, nullptr, nullptr};
std::shared_ptr<LvglFont> g_ui_title_font;
lv_font_t* g_ui_big_tile_font = nullptr;
lv_font_t* g_ui_status_font = nullptr;

lv_font_t* LoadUiBodyFont(int level) {
    if (level < 0 || level >= static_cast<int>(FontSizeLevel::kCount)) {
        return nullptr;
    }
    if (g_ui_body_fonts[level] != nullptr) {
        return g_ui_body_fonts[level];
    }
    void* asset_ptr = nullptr;
    size_t asset_size = 0;
    const char* font_file = kUiBodyFontFiles[level];
    if (!Assets::GetInstance().GetAssetData(font_file, asset_ptr, asset_size) ||
        asset_ptr == nullptr || asset_size == 0) {
        ESP_LOGW(kTag, "assets 中缺少 %s，回退内置子集字库", font_file);
        return nullptr;
    }
    auto* copy = static_cast<uint8_t*>(
        heap_caps_aligned_alloc(16, asset_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (copy == nullptr) {
        copy = static_cast<uint8_t*>(heap_caps_aligned_alloc(16, asset_size, MALLOC_CAP_8BIT));
    }
    if (copy != nullptr) {
        std::memcpy(copy, asset_ptr, asset_size);
        g_ui_body_fonts[level] = cbin_font_create(copy);
        if (g_ui_body_fonts[level] == nullptr) {
            heap_caps_free(copy);
            ESP_LOGW(kTag, "%dpx 全量字库解析失败，回退内置子集字库", kUiBodyFontPx[level]);
        }
    } else {
        ESP_LOGW(kTag, "字库缓冲分配失败，直接引用 assets 映射");
        g_ui_body_fonts[level] = cbin_font_create(static_cast<uint8_t*>(asset_ptr));
    }
    ESP_LOGI(kTag, "ui body font level=%d (%dpx)=%p psram_free=%u", level, kUiBodyFontPx[level],
             static_cast<void*>(g_ui_body_fonts[level]),
             heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    return g_ui_body_fonts[level];
}

const lv_font_t* BodyFont() {
    lv_font_t* font = LoadUiBodyFont(g_font_size_level);
    return font != nullptr ? font : &font_noto_sans_basic_16_4;
}

void InitUiFonts() {
    /* 固定标准档，不再读取/持久化用户字号设置 */
    BodyFont();
}

/* 顶部状态栏专用 20px 全量字库：直接映射 assets 中的 20px 字体，不额外拷贝到 PSRAM。
 * 20px 字库 line_height=31，能完整放进 38px 状态栏且上下留白舒适；
 * 30px 字库 line_height=46 会超出状态栏高度被裁切，因此 20px 是当前栏高下安全上限。 */
const lv_font_t* StatusBarFont() {
    if (g_ui_status_font != nullptr) {
        return g_ui_status_font;
    }
    void* asset_ptr = nullptr;
    size_t asset_size = 0;
    if (Assets::GetInstance().GetAssetData("font_noto_sans_common_20_4.bin", asset_ptr,
                                           asset_size) &&
        asset_ptr != nullptr && asset_size > 0) {
        g_ui_status_font = cbin_font_create(static_cast<uint8_t*>(asset_ptr));
    }
    return g_ui_status_font != nullptr ? g_ui_status_font : BodyFont();
}

/* 标题字体延迟解析：等待 Assets::Apply() 注入全量 30px 主题字体后再锁定缓存，
 * 避免在 SetupUI 早期把仅含 300 字的 BUILTIN_TEXT_FONT 锁死为标题字体。 */
const lv_font_t* TitleFont() {
    if (g_ui_title_font == nullptr) {
        Display* display = Board::GetInstance().GetDisplay();
        if (display != nullptr) {
            Theme* theme = display->GetTheme();
            if (theme != nullptr) {
                auto tf = theme->GetTextFont();
                if (tf != nullptr && tf->font() != nullptr && tf->font() != &BUILTIN_TEXT_FONT) {
                    g_ui_title_font = std::move(tf);
                }
            }
        }
    }
    if (g_ui_title_font != nullptr && g_ui_title_font->font() != nullptr) {
        return g_ui_title_font->font();
    }
    /* 若全量 30px 尚未就绪，使用当前正文字库或内置 30px 兜底（防止中文标题丢字） */
    lv_font_t* body = LoadUiBodyFont(g_font_size_level);
    return body != nullptr ? body : &BUILTIN_TEXT_FONT;
}

/* 一宫格大按钮专用标题字库：直接引用 assets 中映射的全量 30px 字库，
 * 不额外拷贝 2.6MB 到 PSRAM；避免 TitleFont() 在首页创建时尚未注入主题字库
 * 而回退到仅 300 字的 BUILTIN_TEXT_FONT 导致「计时器」只显示「时器」等缺字。 */
const lv_font_t* BigTileTitleFont() {
    if (g_ui_big_tile_font != nullptr) {
        return g_ui_big_tile_font;
    }
    void* asset_ptr = nullptr;
    size_t asset_size = 0;
    if (Assets::GetInstance().GetAssetData("font_noto_sans_common_30_4.bin", asset_ptr,
                                           asset_size) &&
        asset_ptr != nullptr && asset_size > 0) {
        g_ui_big_tile_font = cbin_font_create(static_cast<uint8_t*>(asset_ptr));
    }
    return g_ui_big_tile_font != nullptr ? g_ui_big_tile_font : BodyFont();
}
#endif

const lv_font_t* Body() {
#ifdef ESP_PLATFORM
    return &BUILTIN_TEXT_FONT;
#else
    return g_font != nullptr ? g_font : &lv_font_montserrat_14;
#endif
}

enum class TextSize { kSmall, kBody, kTitle };

const lv_font_t* TextFont(TextSize size) {
#ifdef ESP_PLATFORM
    switch (size) {
        case TextSize::kTitle:
            return TitleFont();
        case TextSize::kSmall:
        case TextSize::kBody:
        default:
            return BodyFont();
    }
#else
    (void)size;
    return Body();
#endif
}

int TextScale(TextSize size) {
#ifdef ESP_PLATFORM
    (void)size;
    return 256;
#else
    /* 模拟器按当前字号档位等比缩放，与真机 16/20/30px 档位保持一致 */
    const int body_px = kUiBodyFontPx[g_font_size_level];
    const int body_scale = body_px * 256 / 30;
    switch (size) {
        case TextSize::kTitle:
            return body_scale * 26 / 17;
        case TextSize::kBody:
            return body_scale;
        case TextSize::kSmall:
        default:
            return body_scale * 15 / 17;
    }
#endif
}

const lv_font_t* ResolveRealFont(const lv_font_t* base, int scale) {
    if (g_font_resolver == nullptr || base != Body()) {
        return nullptr;
    }
    const int px = (scale * 30 + 128) / 256;
    if (px < 6 || px > 120) {
        return nullptr;
    }
    return g_font_resolver(px);
}

/* ---------------- 基础轻量组件（无软件模糊阴影） ---------------- */
void Reset(lv_obj_t* o) {
    lv_obj_remove_style_all(o);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_pad_all(o, 0, 0);
    ui_theme::ApplyNoShadow(o);
}

void EnableClick(lv_obj_t* o, lv_event_cb_t cb = nullptr, void* user = nullptr) {
    lv_obj_add_flag(o, LV_OBJ_FLAG_CLICKABLE);
    /* 按下态轻反馈（不创建图层、不改阴影） */
    lv_obj_set_style_bg_opa(o, LV_OPA_80, LV_STATE_PRESSED);
    if (cb != nullptr) {
        lv_obj_add_event_cb(o, cb, LV_EVENT_CLICKED, user);
    }
}

lv_obj_t* MakeRect(lv_obj_t* parent, int w, int h, lv_color_t color, int radius,
                   lv_opa_t opa = LV_OPA_COVER) {
    lv_obj_t* o = lv_obj_create(parent);
    Reset(o);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_radius(o, radius, 0);
    lv_obj_set_style_bg_color(o, color, 0);
    lv_obj_set_style_bg_opa(o, opa, 0);
    return o;
}

lv_obj_t* MakeCard(lv_obj_t* parent, int w, int h, int radius) {
    lv_obj_t* o = MakeRect(parent, w, h, ui_theme::BgCard(), radius);
    ui_theme::ApplyTicketSurface(o, radius);
    return o;
}

lv_obj_t* MakeLabel(lv_obj_t* parent, const char* text, const lv_font_t* font, lv_color_t color) {
    lv_obj_t* l = lv_label_create(parent);
    lv_label_set_text(l, text);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, color, 0);
    return l;
}

lv_obj_t* MakeScaled(lv_obj_t* parent, const char* text, const lv_font_t* font, lv_color_t color,
                     int scale, bool center_pivot) {
    if (const lv_font_t* real = ResolveRealFont(font, scale)) {
        return MakeLabel(parent, text, real, color);
    }
    lv_obj_t* l = MakeLabel(parent, text, font, color);
    if (scale != 256) {
        lv_obj_set_style_transform_scale_x(l, scale, 0);
        lv_obj_set_style_transform_scale_y(l, scale, 0);
        if (center_pivot) {
            lv_obj_set_style_transform_pivot_x(l, LV_PCT(50), 0);
            lv_obj_set_style_transform_pivot_y(l, LV_PCT(50), 0);
        } else {
            lv_obj_set_style_transform_pivot_x(l, 0, 0);
            lv_obj_set_style_transform_pivot_y(l, 0, 0);
        }
    }
    return l;
}

lv_obj_t* MakeText(lv_obj_t* parent, const char* text, lv_color_t color, TextSize size,
                   bool center_pivot = false) {
    return MakeScaled(parent, text, TextFont(size), color, TextScale(size), center_pivot);
}

/* 顶部状态栏局部字号：固定 20px（当前 38px 栏高下既清晰又不裁切/不拥挤的安全上限）。
 * 真机使用 assets 中映射的 20px 全量字库；模拟器由 FontResolver 按 20px 直接光栅化。 */
constexpr int kStatusBarFontPx = 20;
/* 状态栏图标同步放大到与 20px 文字匹配的上限：38px 栏高下 26px 图标上下各留 6px，
 * 电池图形等比放大到 34×18，主题圆点外径 20px，
 * 状态圆点与主题圆点白环内的实心圆等大（20 - 2×2 = 16px），视觉上才协调。 */
constexpr int kStatusWifiIconPx = 26;
constexpr int kStatusThemeSwatch = 20;
constexpr int kStatusThemeHit = 34;
constexpr int kStatusDotPx = 16;
constexpr int kBatWrapW = 34;
constexpr int kBatWrapH = 18;
constexpr int kBatBodyW = 32;
constexpr int kBatBodyH = 16;
constexpr int kBatFillMaxW = 26;
constexpr int kBatFillH = 8;
/* 状态栏内容整体下沉贴近底部横线：字库行盒底部含下沉留白，居中时墨迹视觉偏上。
 * 文字、右侧图标、主题圆点分别下移到墨迹底部距底线约 3~4px，状态圆点保持与文字视觉居中对齐。 */
constexpr int kStatusTextShiftY = 10;
constexpr int kStatusIconShiftY = 7;
constexpr int kStatusThemeShiftY = 6;
constexpr int kStatusDotShiftY = -4;
lv_obj_t* MakeStatusText(lv_obj_t* parent, const char* text, lv_color_t color) {
#ifdef ESP_PLATFORM
    return MakeLabel(parent, text, StatusBarFont(), color);
#else
    const lv_font_t* f = (g_font_resolver != nullptr) ? g_font_resolver(kStatusBarFontPx) : Body();
    return MakeLabel(parent, text, f, color);
#endif
}

/* 首页局部中文按目标像素渲染：真机以 30px 全量字库为基准等比缩放（绕指定百分比锚点，
 * 不额外加载字库），模拟器由 FontResolver 按目标像素直接光栅化。
 * pivot 百分比用于真机缩放锚点：左中点对齐用 (0, 50)，居中印章用 (50, 50)。 */
lv_obj_t* MakeHomeTextPx(lv_obj_t* parent, const char* text, lv_color_t color, int px,
                         int pivot_x_pct, int pivot_y_pct) {
#ifdef ESP_PLATFORM
    constexpr int kBasePx = 30;
    lv_obj_t* l = MakeLabel(parent, text, BigTileTitleFont(), color);
    const int scale = px * 256 / kBasePx;
    lv_obj_set_style_transform_scale_x(l, scale, 0);
    lv_obj_set_style_transform_scale_y(l, scale, 0);
    lv_obj_set_style_transform_pivot_x(l, LV_PCT(pivot_x_pct), 0);
    lv_obj_set_style_transform_pivot_y(l, LV_PCT(pivot_y_pct), 0);
    return l;
#else
    (void)pivot_x_pct;
    (void)pivot_y_pct;
    const lv_font_t* f = (g_font_resolver != nullptr) ? g_font_resolver(px) : Body();
    return MakeLabel(parent, text, f, color);
#endif
}

/* 首页小智状态标题：24px 局部字号。 */
constexpr int kHomeAiTitlePx = 24;
lv_obj_t* MakeHomeAiTitle(lv_obj_t* parent, const char* text, lv_color_t color) {
    return MakeHomeTextPx(parent, text, color, kHomeAiTitlePx, 0, 50);
}

/* 首页票据票根局部大字：日期/星期与“在线/离线”纸印章统一 26px。 */
constexpr int kHomeDatePx = 26;
constexpr int kHomeStampPx = 26;

const lv_font_t* DigitFont(int px) {
#ifdef ESP_PLATFORM
    if (px >= 40) {
        return &lv_font_montserrat_48;
    }
    if (px >= 24) {
        return &lv_font_montserrat_28;
    }
    return &lv_font_montserrat_14;
#else
    (void)px;
    return Body();
#endif
}

lv_obj_t* MakeDigits(lv_obj_t* parent, const char* text, lv_color_t color, int px,
                     int pivot_x_pct = 0, int pivot_y_pct = 50) {
#ifdef ESP_PLATFORM
    /* 真机 Montserrat 只编入 14/28/48px 三档：按目标像素取最近的可放大基准并等比缩放，
     * 让 36px/64px 等局部大数字与模拟器渲染尺寸保持一致；28/48px 原尺寸直接命中不缩放。 */
    const lv_font_t* base = &lv_font_montserrat_48;
    int base_px = 48;
    if (px <= 14) {
        base = &lv_font_montserrat_14;
        base_px = 14;
    } else if (px <= 28) {
        base = &lv_font_montserrat_28;
        base_px = 28;
    }
    lv_obj_t* l = MakeLabel(parent, text, base, color);
    if (px != base_px) {
        const int scale = px * 256 / base_px;
        lv_obj_set_style_transform_scale_x(l, scale, 0);
        lv_obj_set_style_transform_scale_y(l, scale, 0);
        lv_obj_set_style_transform_pivot_x(l, LV_PCT(pivot_x_pct), 0);
        lv_obj_set_style_transform_pivot_y(l, LV_PCT(pivot_y_pct), 0);
    }
    return l;
#else
    (void)pivot_x_pct;
    (void)pivot_y_pct;
    return MakeScaled(parent, text, DigitFont(px), color, px * 256 / 30, true);
#endif
}

lv_obj_t* MakeIcon20(lv_obj_t* parent, const char* sym, lv_color_t color) {
    return MakeScaled(parent, sym, &font_material_symbols_30_4, color, 170, true);
}

lv_obj_t* MakeIcon(lv_obj_t* parent, const char* sym, lv_color_t color) {
    lv_obj_t* l = lv_label_create(parent);
    lv_label_set_text(l, sym);
    lv_obj_set_style_text_font(l, &font_material_symbols_30_4, 0);
    lv_obj_set_style_text_color(l, color, 0);
    return l;
}

lv_obj_t* MakeDot(lv_obj_t* parent, lv_color_t color, int size) {
    return MakeRect(parent, size, size, color, LV_RADIUS_CIRCLE);
}

/* 16px 中文字库行盒 line_height=25、base_line=9，汉字墨迹在行盒内偏上约 3px；
 * 按钮/胶囊按行盒居中后墨迹视觉偏上，统一补 2px 下移让文字视觉垂直居中。 */
constexpr int kTextOpticalShiftY = 2;
void CenterTextOptically(lv_obj_t* label) {
    lv_obj_center(label);
    lv_obj_set_style_translate_y(label, kTextOpticalShiftY, 0);
}

lv_obj_t* MakePrimaryButton(lv_obj_t* parent, int w, int h, const char* text, lv_event_cb_t cb,
                            void* user, int radius = ui_theme::kRadiusInset) {
    lv_obj_t* b = MakeRect(parent, w, h, ui_theme::AccentForest(), radius);
    lv_obj_set_style_border_width(b, ui_theme::kBorderW, 0);
    lv_obj_set_style_border_color(b, ui_theme::AccentForest(), 0);
    lv_obj_set_style_border_opa(b, LV_OPA_COVER, 0);
    EnableClick(b, cb, user);
    lv_obj_t* l = MakeText(b, text, ui_theme::TextInverse(), TextSize::kBody, true);
    CenterTextOptically(l);
    return b;
}

lv_obj_t* MakeGhostButton(lv_obj_t* parent, int w, int h, const char* text, lv_event_cb_t cb,
                          void* user, int radius = ui_theme::kRadiusInset) {
    lv_obj_t* b = MakeCard(parent, w, h, radius);
    EnableClick(b, cb, user);
    lv_obj_t* l = MakeText(b, text, ui_theme::TextPrimary(), TextSize::kBody, true);
    CenterTextOptically(l);
    return b;
}

/* 页头按钮外框 40px：Home 与返回按钮同尺寸同款胶囊，Home 图标 32px（与页头 32px 标题一致）。
 * 返回箭头字形本身只占字号约一半，需放大到 60px 后墨迹约 26×15px，与 Home 图标（约 20×23px）
 * 视觉体量一致，并在 40px 按钮内尽可能顶满、不裁切。 */
constexpr int kHeaderCtlPx = 32;
constexpr int kBackCtlPx = 60;
/* Home 图标在 30px 字库中墨迹最远点距中心约 14.2px；放大到 40px 后最远约 18.9px，
 * 恰好收在 40×40 圆形按钮内圈（半径约 19px）内并紧贴圆环，不超出圆环。 */
constexpr int kHomeCtlPx = 40;
constexpr int kHeaderCtlBox = 40;
lv_obj_t* MakeHeaderCtlIcon(lv_obj_t* parent, const char* sym, lv_color_t color,
                            int px = kHeaderCtlPx) {
    return MakeScaled(parent, sym, &font_material_symbols_30_4, color, px * 256 / 30, true);
}

/* 返回按钮：与右上角 Home 按钮同款同尺寸（40×40 胶囊），只保留左箭头图标、不显示文字 */
lv_obj_t* MakeBackButton(lv_obj_t* parent, lv_event_cb_t cb) {
    lv_obj_t* b = MakeRect(parent, kHeaderCtlBox, kHeaderCtlBox, ui_theme::HeaderChipBg(),
                           ui_theme::kRadiusPill, ui_theme::HeaderChipOpa());
    lv_obj_set_style_border_width(b, ui_theme::kBorderW, 0);
    lv_obj_set_style_border_color(b, ui_theme::HeaderChipBorder(), 0);
    lv_obj_set_style_border_opa(b, LV_OPA_COVER, 0);
    EnableClick(b, cb, nullptr);
    lv_obj_t* icon = MakeHeaderCtlIcon(b, MATERIAL_SYMBOLS_KEYBOARD_ARROW_LEFT,
                                       ui_theme::TextPrimary(), kBackCtlPx);
    lv_obj_center(icon);
    return b;
}

lv_obj_t* MakeStepButton(lv_obj_t* parent, const char* text, lv_event_cb_t cb, void* user,
                         int w = 48, int h = 44) {
    lv_obj_t* b = MakeRect(parent, w, h, ui_theme::BgCardInset(), 10);
    lv_obj_set_style_border_width(b, ui_theme::kBorderW, 0);
    lv_obj_set_style_border_color(b, ui_theme::BorderCard(), 0);
    lv_obj_set_style_border_opa(b, LV_OPA_COVER, 0);
    EnableClick(b, cb, user);
    lv_obj_t* l = MakeText(b, text, ui_theme::TextPrimary(), TextSize::kBody, true);
    CenterTextOptically(l);
    return b;
}

bool SwitchState(lv_obj_t* sw) {
    return sw != nullptr && reinterpret_cast<intptr_t>(lv_obj_get_user_data(sw)) != 0;
}

void SetSwitchState(lv_obj_t* sw, bool on) {
    if (sw == nullptr || !lv_obj_is_valid(sw)) {
        return;
    }
    lv_obj_set_user_data(sw, reinterpret_cast<void*>(static_cast<intptr_t>(on ? 1 : 0)));
    lv_obj_set_style_bg_color(sw, on ? ui_theme::AccentForest() : ui_theme::BgCardInset(), 0);
    lv_obj_set_style_bg_opa(sw, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(sw, on ? ui_theme::AccentForest() : ui_theme::BorderCard(), 0);
    lv_obj_t* knob = lv_obj_get_child(sw, 0);
    if (knob != nullptr && lv_obj_is_valid(knob)) {
        lv_obj_align(knob, on ? LV_ALIGN_RIGHT_MID : LV_ALIGN_LEFT_MID, on ? -3 : 3, 0);
        lv_obj_set_style_border_color(knob, on ? ui_theme::AccentForest() : ui_theme::BorderCard(),
                                      0);
    }
}

lv_obj_t* MakeSwitch(lv_obj_t* parent, bool on, lv_event_cb_t cb) {
    lv_obj_t* sw = MakeRect(parent, 48, 26, on ? ui_theme::AccentForest() : ui_theme::BgCardInset(),
                            ui_theme::kRadiusPill);
    lv_obj_set_style_border_width(sw, ui_theme::kBorderW, 0);
    lv_obj_set_style_border_color(sw, on ? ui_theme::AccentForest() : ui_theme::BorderCard(), 0);
    lv_obj_set_style_border_opa(sw, LV_OPA_COVER, 0);
    lv_obj_add_flag(sw, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t* knob = MakeRect(sw, 20, 20, ui_theme::TextInverse(), LV_RADIUS_CIRCLE);
    lv_obj_set_style_border_width(knob, ui_theme::kBorderW, 0);
    lv_obj_set_style_border_color(knob, ui_theme::BorderCard(), 0);
    lv_obj_set_style_border_opa(knob, LV_OPA_COVER, 0);
    SetSwitchState(sw, on);
    if (cb != nullptr) {
        lv_obj_add_event_cb(sw, cb, LV_EVENT_CLICKED, nullptr);
    }
    return sw;
}

void AddBackground(lv_obj_t* parent) {
    lv_obj_t* bg = MakeRect(parent, ui_theme::kScreenW, ui_theme::kScreenH, ui_theme::BgTop(), 0);
    lv_obj_set_pos(bg, 0, 0);
    ui_theme::ApplyScreenGradient(bg);
    lv_obj_remove_flag(bg, LV_OBJ_FLAG_CLICKABLE);
}

/* 票据虚线分隔 + 左右两侧半圆缺口遮罩（零阴影、纯 LVGL 原生图元）。 */
void AddTicketDivider(lv_obj_t* card, lv_obj_t* page_parent, int card_x, int card_y, int card_w,
                      int divider_y, lv_color_t notch_color, const lv_point_precise_t line_pts[2]) {
    lv_obj_t* dash = lv_line_create(card);
    Reset(dash);
    lv_line_set_points(dash, line_pts, 2);
    lv_obj_set_pos(dash, 0, divider_y);
    lv_obj_set_style_line_width(dash, 1, 0);
    lv_obj_set_style_line_color(dash, ui_theme::BorderDashed(), 0);
    lv_obj_set_style_line_opa(dash, LV_OPA_COVER, 0);
    lv_obj_set_style_line_dash_width(dash, ui_theme::kTicketDashW, 0);
    lv_obj_set_style_line_dash_gap(dash, ui_theme::kTicketDashGap, 0);

    const int notch_d = ui_theme::kTicketNotchD;
    const int notch_r = notch_d / 2;
    auto make_notch = [&](int local_x) {
        lv_obj_t* n = MakeRect(card, notch_d, notch_d, notch_color, LV_RADIUS_CIRCLE);
        lv_obj_set_pos(n, local_x, divider_y - notch_r);
        lv_obj_set_style_border_width(n, ui_theme::kBorderW, 0);
        lv_obj_set_style_border_color(n, ui_theme::BorderCard(), 0);
        lv_obj_set_style_border_opa(n, LV_OPA_COVER, 0);
    };
    make_notch(-notch_r - 1);
    make_notch(card_w - notch_r - 1);

    /* 在外层页面上用 2px 细条遮盖卡片外框缺口处竖线，使两侧半圆呈现真实纸票模切感。 */
    lv_obj_t* mask_l = MakeRect(page_parent, 2, notch_d - 2, notch_color, 0);
    lv_obj_set_pos(mask_l, card_x, card_y + divider_y - notch_r + 1);
    lv_obj_t* mask_r = MakeRect(page_parent, 2, notch_d - 2, notch_color, 0);
    lv_obj_set_pos(mask_r, card_x + card_w - 2, card_y + divider_y - notch_r + 1);
}

/* ---------------- 全局设备状态辅助 ---------------- */
struct LiveDeviceInfo {
    const char* state_text = "待命";
    lv_color_t state_color = C_GREEN;
    bool listening = false;
    bool busy = false;
    bool wifi_connected = true;
    int battery_percent = 100;
    bool battery_charging = false;
    bool has_battery = false;
};

LiveDeviceInfo QueryDeviceInfo() {
    LiveDeviceInfo info;
#ifdef ESP_PLATFORM
    switch (Application::GetInstance().GetDeviceState()) {
        case kDeviceStateConnecting:
            info.state_text = "连接中";
            info.state_color = C_BLUE;
            info.busy = true;
            break;
        case kDeviceStateListening:
            info.state_text = "聆听中";
            info.state_color = C_DANGER;
            info.listening = true;
            info.busy = true;
            break;
        case kDeviceStateSpeaking:
            info.state_text = "回复中";
            info.state_color = C_BLUE;
            info.busy = true;
            break;
        case kDeviceStateNotifying:
            info.state_text = "播报中";
            info.state_color = C_YELLOW;
            info.busy = true;
            break;
        case kDeviceStateWifiConfiguring:
            info.state_text = "配网中";
            info.state_color = C_YELLOW;
            break;
        case kDeviceStateStarting:
        case kDeviceStateActivating:
            info.state_text = "启动中";
            info.state_color = C_MUTED;
            break;
        case kDeviceStateFatalError:
            info.state_text = "异常";
            info.state_color = C_DANGER;
            break;
        default:
            info.state_text = "待命";
            info.state_color = C_GREEN;
            break;
    }
    info.wifi_connected = WifiManager::GetInstance().IsConnected();
    int level = 100;
    bool charging = false;
    bool discharging = false;
    if (Board::GetInstance().GetBatteryLevel(level, charging, discharging)) {
        info.has_battery = true;
        info.battery_percent = std::clamp(level, 0, 100);
        info.battery_charging = charging;
    }
#else
    if (XzClient::Get().IsConnecting()) {
        info.state_text = "连接中";
        info.state_color = C_BLUE;
        info.busy = true;
    } else if (!XzClient::Get().IsConnected()) {
        info.state_text = "未连接";
        info.state_color = C_MUTED;
    }
    info.wifi_connected = true;
    info.has_battery = true;
    info.battery_percent = 85;
    info.battery_charging = false;
#endif
    return info;
}

/* ---------------- 全局状态栏 & 时钟注册表 ---------------- */
struct StatusBarSlot {
    lv_obj_t* clock = nullptr;
    lv_obj_t* dot = nullptr;
    lv_obj_t* state = nullptr;
    lv_obj_t* wifi = nullptr;
    lv_obj_t* bat_fill = nullptr;
    lv_obj_t* bat_pct = nullptr;
};
constexpr int kMaxStatusBars = 12;
StatusBarSlot g_status_bars[kMaxStatusBars] = {};
int g_status_bar_count = 0;

struct ClockEntry {
    lv_obj_t* time = nullptr;
    lv_obj_t* date = nullptr;
};
constexpr int kMaxClocks = 16;
ClockEntry g_clocks[kMaxClocks] = {};
int g_clock_count = 0;
int g_last_clock_min = -1;
int g_last_clock_mday = -1;

void RefreshClocks(bool force) {
    struct tm tmv{};
    if (!LocalTimeNow(tmv)) {
        return;
    }
    const int cur_min = tmv.tm_hour * 60 + tmv.tm_min;
    if (!force && cur_min == g_last_clock_min && tmv.tm_mday == g_last_clock_mday) {
        return;
    }
    g_last_clock_min = cur_min;
    g_last_clock_mday = tmv.tm_mday;

    char time_buf[16];
    std::snprintf(time_buf, sizeof(time_buf), "%02d:%02d", tmv.tm_hour, tmv.tm_min);
    static const char* kWday[7] = {"周日", "周一", "周二", "周三", "周四", "周五", "周六"};
    char date_buf[32];
    std::snprintf(date_buf, sizeof(date_buf), "%d月%d日 · %s", tmv.tm_mon + 1, tmv.tm_mday,
                  kWday[tmv.tm_wday % 7]);

    for (int i = 0; i < g_clock_count; ++i) {
        SetLabelIfChanged(g_clocks[i].time, time_buf);
        if (g_clocks[i].date != nullptr) {
            SetLabelIfChanged(g_clocks[i].date, date_buf);
        }
    }
    for (int i = 0; i < g_status_bar_count; ++i) {
        SetLabelIfChanged(g_status_bars[i].clock, time_buf);
    }
}

void RegisterClock(lv_obj_t* time_label, lv_obj_t* date_label) {
    if (time_label == nullptr) {
        return;
    }
    for (int i = 0; i < g_clock_count; ++i) {
        if (g_clocks[i].time == time_label || !lv_obj_is_valid(g_clocks[i].time)) {
            g_clocks[i].time = time_label;
            g_clocks[i].date = date_label;
            return;
        }
    }
    if (g_clock_count < kMaxClocks) {
        g_clocks[g_clock_count++] = ClockEntry{time_label, date_label};
    }
}

void OnCycleTheme(lv_event_t*);

/* 顶部状态栏（y=0..38）：透明透出顶部渐变，左右严格内缩 48px 避开物理圆角。
 * show_theme_dot=true 时在状态栏最左侧显示极简圆形主题色点按钮（点击按 0→5 循环切换 6 套主题）。 */
lv_obj_t* CreateStatusBar(lv_obj_t* parent, bool show_theme_dot = false) {
    lv_obj_t* bar = MakeRect(parent, ui_theme::kScreenW, ui_theme::kStatusBarH, ui_theme::BgTop(),
                             0, LV_OPA_TRANSP);
    lv_obj_set_pos(bar, 0, 0);
    lv_obj_set_style_border_side(bar, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(bar, ui_theme::kBorderW, 0);
    lv_obj_set_style_border_color(bar, ui_theme::StatusbarDivider(), 0);
    lv_obj_set_style_border_opa(bar, ui_theme::kStatusbarDividerOpa, 0);

    int clock_x = ui_theme::kCornerSafeX;
    if (show_theme_dot) {
        /* 34×34 易触控隐形热区 + 居中 20×20 主题强调色圆点（白细边，零阴影） */
        lv_obj_t* hit = MakeRect(bar, kStatusThemeHit, kStatusThemeHit, ui_theme::BgCard(),
                                 LV_RADIUS_CIRCLE, LV_OPA_TRANSP);
        lv_obj_align(hit, LV_ALIGN_LEFT_MID,
                     ui_theme::kCornerSafeX - (kStatusThemeHit - kStatusThemeSwatch) / 2,
                     kStatusThemeShiftY);
        EnableClick(hit, OnCycleTheme, nullptr);

        lv_obj_t* swatch = MakeRect(hit, kStatusThemeSwatch, kStatusThemeSwatch,
                                    ui_theme::Accent(), LV_RADIUS_CIRCLE);
        lv_obj_set_style_border_width(swatch, 2, 0);
        lv_obj_set_style_border_color(swatch, ui_theme::TextInverse(), 0);
        lv_obj_set_style_border_opa(swatch, LV_OPA_COVER, 0);
        lv_obj_center(swatch);
        clock_x = ui_theme::kCornerSafeX + kStatusThemeSwatch + 10;
    }

    const lv_color_t sb_fg = ui_theme::TextStatusBar();
    /* 左侧状态组（时钟 + 连接状态点 + 状态文字）用 Flex 横排：20px 字号下自动适配文本宽度，
     * 避免沿用 16px 时的固定偏移导致时钟、圆点与状态文字重叠。 */
    lv_obj_t* left_grp = MakeRect(bar, LV_SIZE_CONTENT, ui_theme::kStatusBarH, ui_theme::BgTop(),
                                  0, LV_OPA_TRANSP);
    lv_obj_set_flex_flow(left_grp, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(left_grp, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(left_grp, 8, 0);
    lv_obj_align(left_grp, LV_ALIGN_LEFT_MID, clock_x, kStatusTextShiftY);

    lv_obj_t* clock = MakeStatusText(left_grp, "--:--", sb_fg);
    lv_obj_t* dot = MakeDot(left_grp, ui_theme::Accent(), kStatusDotPx);
    lv_obj_set_style_translate_y(dot, kStatusDotShiftY, 0);
    lv_obj_t* st = MakeStatusText(left_grp, "待命", sb_fg);

    /* 右侧状态组（Wi-Fi + 电池图标 + 电量百分比）：使用 Flex 横排右对齐到安全区内，
     * 自动适配 20px 实机字体与 100% 四字符宽度，彻底杜绝图标与电量数字重叠。 */
    lv_obj_t* right_grp = MakeRect(bar, LV_SIZE_CONTENT, ui_theme::kStatusBarH, ui_theme::BgTop(),
                                   0, LV_OPA_TRANSP);
    lv_obj_set_flex_flow(right_grp, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(right_grp, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(right_grp, 8, 0);
    lv_obj_align(right_grp, LV_ALIGN_RIGHT_MID, -ui_theme::kCornerSafeX, kStatusIconShiftY);

    lv_obj_t* wifi = MakeScaled(right_grp, MATERIAL_SYMBOLS_WIFI, &font_material_symbols_30_4,
                                sb_fg, kStatusWifiIconPx * 256 / 30, true);

    lv_obj_t* bat_wrap = MakeRect(right_grp, kBatWrapW, kBatWrapH, ui_theme::BgCard(), 0,
                                  LV_OPA_TRANSP);
    lv_obj_t* bat = MakeRect(bat_wrap, kBatBodyW, kBatBodyH, ui_theme::BgCard(), 4, LV_OPA_TRANSP);
    lv_obj_set_style_border_width(bat, 1, 0);
    lv_obj_set_style_border_color(bat, sb_fg, 0);
    lv_obj_set_style_border_opa(bat, LV_OPA_COVER, 0);
    lv_obj_align(bat, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_t* fill = MakeRect(bat, kBatFillMaxW, kBatFillH, ui_theme::AccentForest(), 2);
    lv_obj_align(fill, LV_ALIGN_LEFT_MID, 3, 0);
    lv_obj_t* nub = MakeRect(bat_wrap, 2, 7, sb_fg, 1);
    lv_obj_align(nub, LV_ALIGN_RIGHT_MID, 0, 0);

    lv_obj_t* bat_pct = MakeStatusText(right_grp, "", sb_fg);
    lv_obj_set_style_pad_left(bat_pct, 2, 0);

    StatusBarSlot slot{clock, dot, st, wifi, fill, bat_pct};
    bool stored = false;
    for (int i = 0; i < g_status_bar_count; ++i) {
        if (g_status_bars[i].clock == nullptr || !lv_obj_is_valid(g_status_bars[i].clock)) {
            g_status_bars[i] = slot;
            stored = true;
            break;
        }
    }
    if (!stored && g_status_bar_count < kMaxStatusBars) {
        g_status_bars[g_status_bar_count++] = slot;
    }

    RefreshClocks(true);
    return st;
}

void RefreshStatusBars(const LiveDeviceInfo& info) {
    char pct_buf[12] = "";
    if (info.has_battery) {
        std::snprintf(pct_buf, sizeof(pct_buf), "%d%%", info.battery_percent);
    }
    const int fill_w = std::clamp(info.battery_percent * kBatFillMaxW / 100, 3, kBatFillMaxW);
    const lv_color_t bat_col =
        info.battery_charging
            ? ui_theme::TileButterFg()
            : (info.battery_percent <= 20 ? ui_theme::AccentApricot() : ui_theme::AccentForest());

    for (int i = 0; i < g_status_bar_count; ++i) {
        const auto& s = g_status_bars[i];
        if (s.state == nullptr || !lv_obj_is_valid(s.state)) {
            continue;
        }
        SetLabelIfChanged(s.state, info.state_text);
        if (s.dot != nullptr && lv_obj_is_valid(s.dot)) {
            lv_obj_set_style_bg_color(s.dot, info.state_color, 0);
        }
        if (s.wifi != nullptr && lv_obj_is_valid(s.wifi)) {
            SetLabelIfChanged(
                s.wifi, info.wifi_connected ? MATERIAL_SYMBOLS_WIFI : MATERIAL_SYMBOLS_WIFI_OFF);
            lv_obj_set_style_text_color(
                s.wifi,
                info.wifi_connected ? ui_theme::TextStatusBar() : ui_theme::TextStatusBarMuted(),
                0);
        }
        if (s.bat_fill != nullptr && lv_obj_is_valid(s.bat_fill)) {
            lv_obj_set_width(s.bat_fill, fill_w);
            lv_obj_set_style_bg_color(s.bat_fill, bat_col, 0);
        }
        if (s.bat_pct != nullptr && lv_obj_is_valid(s.bat_pct)) {
            if (info.has_battery) {
                lv_obj_clear_flag(s.bat_pct, LV_OBJ_FLAG_HIDDEN);
                SetLabelIfChanged(s.bat_pct, pct_buf);
            } else {
                lv_obj_add_flag(s.bat_pct, LV_OBJ_FLAG_HIDDEN);
            }
        }
    }
}

/* ---------------- 导航回调 ---------------- */
/* 首页一宫格切页手势进行中时，抑制 CLICKED 导航，避免滑动误入功能页 */
bool g_home_swipe_active = false;
void ScrollHomeToPage(int page_idx, bool animate);
void OnBack(lv_event_t*) { UiManager::GetInstance().Back(); }
void OnHome(lv_event_t*) {
    /* 右上角小房子：切回 home 页并把一宫格分页复位到第 0 页（小智首页），
     * 避免从某个功能按钮页进入子页后点小房子仍停留在大按钮页。 */
    UiManager::GetInstance().ShowPage("home", true);
    ScrollHomeToPage(0, false);
}
void OnNavTo(lv_event_t* e) {
    if (g_home_swipe_active) {
        g_home_swipe_active = false;
        return;
    }
    const char* page = static_cast<const char*>(lv_event_get_user_data(e));
    if (page != nullptr) {
        UiManager::GetInstance().ShowPage(page);
    }
}

/* 标题栏局部字号：在原 30px 标题字库基础上 +2px（即 32px，只作用于页头标题栏）。
 * 真机直接映射 assets 中全量 30px 字库再等比放大，避免回退子集字库缺字；
 * 模拟器由 FontResolver 直接按 32px 光栅化，与真机视觉字号一致。
 * 标题垂直位置：真机行盒 46px（墨迹中心约在 y=66）；模拟器 32px 字体墨迹贴行盒顶，
 * 需下移 4px 使视觉中心与返回/Home 按钮及真机一致。 */
constexpr int kHeaderTitleExtraPx = 2;
#ifdef ESP_PLATFORM
constexpr int kHeaderTitleY = 48;
#else
constexpr int kHeaderTitleY = 52;
#endif
lv_obj_t* MakeHeaderTitle(lv_obj_t* parent, const char* text, lv_color_t col) {
#ifdef ESP_PLATFORM
    constexpr int kDeviceTitleBasePx = 30;
    lv_obj_t* l = MakeLabel(parent, text, BigTileTitleFont(), col);
    const int scale = (kDeviceTitleBasePx + kHeaderTitleExtraPx) * 256 / kDeviceTitleBasePx;
    lv_obj_set_style_transform_scale_x(l, scale, 0);
    lv_obj_set_style_transform_scale_y(l, scale, 0);
    lv_obj_set_style_transform_pivot_x(l, LV_PCT(50), 0);
    lv_obj_set_style_transform_pivot_y(l, LV_PCT(50), 0);
    return l;
#else
    const int px = 30 + kHeaderTitleExtraPx;
    const lv_font_t* f = (g_font_resolver != nullptr) ? g_font_resolver(px) : Body();
    return MakeLabel(parent, text, f, col);
#endif
}

/* ---------------- 统一页头（y=44..84，深林炭灰标题 + 浅明胶囊控件） ---------------- */
void CreateHeader(lv_obj_t* parent, const char* title, lv_event_cb_t right_cb = OnHome,
                  const char* right_icon = MATERIAL_SYMBOLS_HOME) {
    lv_obj_t* back = MakeBackButton(parent, OnBack);
    lv_obj_set_pos(back, ui_theme::kPagePadX, 46);

    if (title != nullptr) {
        lv_obj_t* t = MakeHeaderTitle(parent, title, ui_theme::TextStatusBar());
        lv_obj_set_width(t, 240);
        lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
        lv_obj_align(t, LV_ALIGN_TOP_MID, 0, kHeaderTitleY);
    }

    if (right_cb != nullptr && right_icon != nullptr) {
        lv_obj_t* rb = MakeRect(parent, kHeaderCtlBox, kHeaderCtlBox, ui_theme::HeaderChipBg(),
                                ui_theme::kRadiusPill, ui_theme::HeaderChipOpa());
        lv_obj_set_style_border_width(rb, ui_theme::kBorderW, 0);
        lv_obj_set_style_border_color(rb, ui_theme::HeaderChipBorder(), 0);
        lv_obj_set_style_border_opa(rb, LV_OPA_COVER, 0);
        EnableClick(rb, right_cb, nullptr);
        const bool is_home_icon = std::strcmp(right_icon, MATERIAL_SYMBOLS_HOME) == 0;
        const int icon_px = is_home_icon ? kHomeCtlPx : kHeaderCtlPx;
        lv_obj_t* ic = MakeHeaderCtlIcon(rb, right_icon, ui_theme::TextPrimary(), icon_px);
        lv_obj_center(ic);
        if (is_home_icon) {
            /* Home 图标在圆形按钮内视觉略偏下，上移 1px 视觉居中。 */
            lv_obj_set_style_translate_y(ic, -1, 0);
        }
        lv_obj_set_pos(rb, ui_theme::kScreenW - ui_theme::kPagePadX - kHeaderCtlBox, 46);
    }
}

/* ---------------- 清晰 LVGL 矢量天气图标（零位图、零阴影，一眼辨识） ---------------- */
enum class WeatherGlyphKind : int {
    kNone = 0,
    kSun = 1,
    kPartly = 2,
    kCloud = 3,
    kRain = 4,
    kSnow = 5,
    kStorm = 6,
};

WeatherGlyphKind WeatherCodeToKind(int code) {
    if (code < 0) {
        return WeatherGlyphKind::kNone;
    }
    if (code == 0) {
        return WeatherGlyphKind::kSun;
    }
    if (code == 1 || code == 2) {
        return WeatherGlyphKind::kPartly;
    }
    if (code >= 95) {
        return WeatherGlyphKind::kStorm;
    }
    if ((code >= 71 && code <= 77) || code == 85 || code == 86) {
        return WeatherGlyphKind::kSnow;
    }
    if ((code >= 51 && code <= 67) || (code >= 80 && code <= 82)) {
        return WeatherGlyphKind::kRain;
    }
    return WeatherGlyphKind::kCloud;
}

lv_obj_t* CreateWeatherGlyphSlot(lv_obj_t* parent, int size) {
    lv_obj_t* slot = lv_obj_create(parent);
    Reset(slot);
    lv_obj_set_size(slot, size, size);
    lv_obj_remove_flag(slot, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_user_data(slot, nullptr);
    return slot;
}

void DrawWeatherCloud(lv_obj_t* slot, int s, int ox, int oy, int scale_pct, lv_color_t col) {
    auto sc = [s, scale_pct](int v) { return std::max(2, (v * s * scale_pct) / 3600); };
    const int base_w = sc(24);
    const int base_h = sc(10);
    const int puff_l = sc(12);
    const int puff_r = sc(15);
    lv_obj_t* p1 = MakeRect(slot, puff_l, puff_l, col, LV_RADIUS_CIRCLE);
    lv_obj_set_pos(p1, ox + sc(2), oy + sc(4));
    lv_obj_t* p2 = MakeRect(slot, puff_r, puff_r, col, LV_RADIUS_CIRCLE);
    lv_obj_set_pos(p2, ox + sc(9), oy);
    lv_obj_t* base = MakeRect(slot, base_w, base_h, col, LV_RADIUS_CIRCLE);
    lv_obj_set_pos(base, ox, oy + sc(7));
}

void SetWeatherGlyph(lv_obj_t* slot, int wmo_code, int size) {
    if (slot == nullptr || !lv_obj_is_valid(slot)) {
        return;
    }
    const WeatherGlyphKind kind = WeatherCodeToKind(wmo_code);
    const int tag = static_cast<int>(kind) * 64 + size;
    if (reinterpret_cast<intptr_t>(lv_obj_get_user_data(slot)) == tag) {
        return;
    }
    lv_obj_set_user_data(slot, reinterpret_cast<void*>(static_cast<intptr_t>(tag)));
    lv_obj_clean(slot);
    if (kind == WeatherGlyphKind::kNone) {
        return;
    }

    auto px = [size](int v) { return (v * size + 18) / 36; };
    const lv_color_t sun_col = lv_color_hex(0xF0A432);
    const lv_color_t sun_halo = lv_color_hex(0xF8D58B);
    const lv_color_t cloud_col = lv_color_hex(0x7496AE);
    const lv_color_t cloud_back = lv_color_hex(0x9BB6C9);
    const lv_color_t rain_col = lv_color_hex(0x4A90D9);
    const lv_color_t snow_col = lv_color_hex(0x63A9E0);
    const lv_color_t bolt_col = lv_color_hex(0xF0A432);

    switch (kind) {
        case WeatherGlyphKind::kSun: {
            /* 暖黄太阳圆心 + 4 向短光芒 + 柔和光圈，清晰醒目 */
            const int ray_l = std::max(3, px(6));
            const int ray_t = std::max(2, px(3));
            lv_obj_t* r_top = MakeRect(slot, ray_t, ray_l, sun_col, LV_RADIUS_CIRCLE);
            lv_obj_align(r_top, LV_ALIGN_TOP_MID, 0, px(1));
            lv_obj_t* r_bot = MakeRect(slot, ray_t, ray_l, sun_col, LV_RADIUS_CIRCLE);
            lv_obj_align(r_bot, LV_ALIGN_BOTTOM_MID, 0, -px(1));
            lv_obj_t* r_l = MakeRect(slot, ray_l, ray_t, sun_col, LV_RADIUS_CIRCLE);
            lv_obj_align(r_l, LV_ALIGN_LEFT_MID, px(1), 0);
            lv_obj_t* r_r = MakeRect(slot, ray_l, ray_t, sun_col, LV_RADIUS_CIRCLE);
            lv_obj_align(r_r, LV_ALIGN_RIGHT_MID, -px(1), 0);

            const int halo_d = std::max(10, px(20));
            lv_obj_t* halo = MakeRect(slot, halo_d, halo_d, sun_halo, LV_RADIUS_CIRCLE);
            lv_obj_center(halo);
            const int core_d = std::max(8, px(15));
            lv_obj_t* core = MakeRect(slot, core_d, core_d, sun_col, LV_RADIUS_CIRCLE);
            lv_obj_center(core);
            break;
        }
        case WeatherGlyphKind::kPartly: {
            /* 右上暖黄太阳 + 前景柔和白云（多云） */
            const int sun_d = std::max(7, px(14));
            lv_obj_t* sun = MakeRect(slot, sun_d, sun_d, sun_col, LV_RADIUS_CIRCLE);
            lv_obj_set_pos(sun, px(16), px(3));
            DrawWeatherCloud(slot, size, px(4), px(12), 100, cloud_col);
            break;
        }
        case WeatherGlyphKind::kCloud: {
            /* 双层柔雾云朵（阴天/雾） */
            DrawWeatherCloud(slot, size, px(10), px(7), 82, cloud_back);
            DrawWeatherCloud(slot, size, px(4), px(13), 100, cloud_col);
            break;
        }
        case WeatherGlyphKind::kRain: {
            /* 云朵 + 3 滴清晰蓝雨滴 */
            DrawWeatherCloud(slot, size, px(5), px(4), 100, cloud_col);
            const int dw = std::max(2, px(3));
            const int dh = std::max(4, px(7));
            for (int i = 0; i < 3; ++i) {
                lv_obj_t* drop = MakeRect(slot, dw, dh, rain_col, LV_RADIUS_CIRCLE);
                lv_obj_set_pos(drop, px(9 + i * 7), px(24 + (i == 1 ? 3 : 0)));
            }
            break;
        }
        case WeatherGlyphKind::kSnow: {
            /* 冰蓝云朵 + 3 颗雪花圆点 */
            DrawWeatherCloud(slot, size, px(5), px(4), 100, cloud_back);
            const int d = std::max(3, px(5));
            for (int i = 0; i < 3; ++i) {
                lv_obj_t* fl = MakeRect(slot, d, d, snow_col, LV_RADIUS_CIRCLE);
                lv_obj_set_pos(fl, px(8 + i * 7), px(25 + (i == 1 ? 3 : 0)));
            }
            break;
        }
        case WeatherGlyphKind::kStorm: {
            /* 深灰云朵 + 醒目暖黄闪电 */
            DrawWeatherCloud(slot, size, px(5), px(4), 100, lv_color_hex(0x5E7488));
            const int bw = std::max(3, px(6));
            const int bh = std::max(3, px(5));
            lv_obj_t* b1 = MakeRect(slot, bw, bh, bolt_col, 2);
            lv_obj_set_pos(b1, px(15), px(22));
            lv_obj_t* b2 = MakeRect(slot, bw, bh, bolt_col, 2);
            lv_obj_set_pos(b2, px(13), px(26));
            lv_obj_t* b3 = MakeRect(slot, std::max(2, px(4)), std::max(3, px(5)), bolt_col, 2);
            lv_obj_set_pos(b3, px(15), px(29));
            break;
        }
        default:
            break;
    }
}

/* ---------------- 前向声明 ---------------- */
void WeatherRender();
void AlarmRender();
void TimerRender();
void MusicRender();
void HanziSync();
void IdeaBoxRender();
void RoutineRender();
void RefreshHomeLiveState(const LiveDeviceInfo& info);
void OpenVolumeModal();
void CloseVolumeModal();

/* ================= 首页（纸感票据风 · 6 主题 · 双页左右滑动分页） ================= */
lv_obj_t* g_home_orb = nullptr;
lv_obj_t* g_home_ring = nullptr;
lv_obj_t* g_home_online_stamp = nullptr;
lv_obj_t* g_home_online_label = nullptr;
lv_obj_t* g_home_ai_title = nullptr;
lv_obj_t* g_home_ai_stamp = nullptr;
lv_obj_t* g_home_ai_stamp_label = nullptr;
lv_obj_t* g_home_weather_city = nullptr;
lv_obj_t* g_home_weather_temp = nullptr;
lv_obj_t* g_home_weather_desc = nullptr;
lv_obj_t* g_home_weather_icon = nullptr;
/* 首页天气内嵌卡图标尺寸：创建占位与 WeatherRender 刷新共用，避免两处不一致。 */
constexpr int kHomeWeatherIconPx = 52;
lv_obj_t* g_home_badge_timer = nullptr;
lv_obj_t* g_home_badge_alarm = nullptr;
lv_obj_t* g_home_badge_music = nullptr;
lv_obj_t* g_home_badge_routine = nullptr;
/* 首页分页：第 0 页为全屏小智首页，第 1、2 页为四宫格功能页（每页 2×2 四个功能按钮）。
 * 每次左右滑动切换一页，点击图标盒进入对应功能页。 */
constexpr int kHomePageCount = 3;
constexpr int kHomeGridCols = 2;
constexpr int kHomeGridRows = 2;
constexpr int kHomeGridPerPage = kHomeGridCols * kHomeGridRows; /* 4 */
constexpr int kHomeTileTotal = 8;
lv_obj_t* g_home_pager = nullptr;
lv_obj_t* g_home_dot[kHomePageCount] = {nullptr};
int g_home_page_index = 0;
bool g_home_peek_played = false;
lv_timer_t* g_home_peek_timer = nullptr;

void UpdateHomePagerIndicator(int page_idx) {
    g_home_page_index = (page_idx >= 0 && page_idx < kHomePageCount) ? page_idx : 0;
    int cursor_x = 11;
    for (int i = 0; i < kHomePageCount; ++i) {
        if (g_home_dot[i] == nullptr || !lv_obj_is_valid(g_home_dot[i])) {
            continue;
        }
        const bool active = (i == g_home_page_index);
        const int w = active ? 20 : 8;
        lv_obj_set_size(g_home_dot[i], w, 8);
        lv_obj_set_style_bg_color(g_home_dot[i],
                                  active ? ui_theme::Accent() : ui_theme::BorderStrong(), 0);
        lv_obj_set_pos(g_home_dot[i], cursor_x, 10);
        cursor_x += w + 5;
    }
}

void ScrollHomeToPage(int page_idx, bool animate) {
    const int target = std::clamp(page_idx, 0, kHomePageCount - 1);
    UpdateHomePagerIndicator(target);
    if (g_home_pager != nullptr && lv_obj_is_valid(g_home_pager)) {
        lv_obj_scroll_to_x(g_home_pager, target * ui_theme::kScreenW,
                           animate ? LV_ANIM_ON : LV_ANIM_OFF);
    }
}

void OnHomePagerDotClick(lv_event_t* e) {
    const int idx = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    ScrollHomeToPage(idx, true);
}

/* 功能按钮点击判定：事件只绑在图标盒上，且只有“原地短按”才进入对应功能页。
 * 一旦发生水平滑动、拖拽或跨页，立即取消点击，避免滑动时误进入功能。 */
struct HomeTileTapInfo {
    const char* page;
    int index;
};
struct HomeTileTapState {
    lv_obj_t* page = nullptr;
    int start_x = 0;
    int start_y = 0;
    int start_scroll_x = 0;
    uint32_t start_tick = 0;
    bool active = false;
};
HomeTileTapState g_home_tile_tap;
HomeTileTapInfo g_home_tile_info[kHomeTileTotal];

void CancelHomeTileTap(lv_event_t*) { g_home_tile_tap.active = false; }

/* 首页分页手势：LVGL 原生滚动带惯性抛掷，快速轻滑会一次跨 2~3 页。
 * 关闭原生滚动后由 LV_EVENT_GESTURE 驱动，一次手势（gesture_sent 只置一次）
 * 严格只前进/后退一页。 */
void OnHomePagerGesture(lv_event_t*) {
    const lv_indev_t* indev = lv_indev_get_act();
    if (indev == nullptr) {
        return;
    }
    const lv_dir_t dir = lv_indev_get_gesture_dir(indev);
    if (dir != LV_DIR_LEFT && dir != LV_DIR_RIGHT) {
        return;
    }
    CancelHomeTileTap(nullptr);
    g_home_swipe_active = true;
    ScrollHomeToPage(g_home_page_index + (dir == LV_DIR_LEFT ? 1 : -1), true);
}

void OnHomePagerPress(lv_event_t*) { g_home_swipe_active = false; }

void OnHomeBigTilePointer(lv_event_t* e) {
    const lv_event_code_t code = lv_event_get_code(e);
    auto* info = static_cast<HomeTileTapInfo*>(lv_event_get_user_data(e));
    lv_obj_t* page = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
    if (info == nullptr || info->page == nullptr || page == nullptr) {
        return;
    }

    const lv_indev_t* indev = lv_indev_get_act();
    lv_point_t pt = {0, 0};
    if (indev != nullptr) {
        lv_indev_get_point(indev, &pt);
    }
    const int scroll_x = (g_home_pager != nullptr && lv_obj_is_valid(g_home_pager))
                             ? lv_obj_get_scroll_x(g_home_pager)
                             : 0;

    if (code == LV_EVENT_PRESSED) {
        g_home_swipe_active = false;
        g_home_tile_tap.page = page;
        g_home_tile_tap.start_x = pt.x;
        g_home_tile_tap.start_y = pt.y;
        g_home_tile_tap.start_scroll_x = scroll_x;
        g_home_tile_tap.start_tick = lv_tick_get();
        g_home_tile_tap.active = (indev != nullptr);
        return;
    }

    if (!g_home_tile_tap.active || g_home_tile_tap.page != page) {
        return;
    }
    if (code == LV_EVENT_PRESS_LOST) {
        g_home_tile_tap.active = false;
        return;
    }
    if (code != LV_EVENT_RELEASED) {
        return;
    }
    g_home_tile_tap.active = false;

    const int dx = pt.x - g_home_tile_tap.start_x;
    const int dy = pt.y - g_home_tile_tap.start_y;
    const int adx = dx < 0 ? -dx : dx;
    const int ady = dy < 0 ? -dy : dy;
    const int scroll_delta = scroll_x - g_home_tile_tap.start_scroll_x;
    const int abs_scroll_delta = scroll_delta < 0 ? -scroll_delta : scroll_delta;
    const uint32_t elapsed = lv_tick_elaps(g_home_tile_tap.start_tick);

    /* 位移 <= 12px、容器未滚动、短按 <= 600ms、且仍停在该页，才认定为点击 */
    if (adx <= 12 && ady <= 12 && abs_scroll_delta <= 2 && elapsed <= 600 &&
        g_home_page_index == info->index) {
        UiManager::GetInstance().ShowPage(info->page);
    }
}

void HomePeekAnimCb(void* obj, int32_t v) {
    auto* pager = static_cast<lv_obj_t*>(obj);
    if (pager != nullptr && lv_obj_is_valid(pager)) {
        lv_obj_scroll_to_x(pager, v, LV_ANIM_OFF);
    }
}

void HomePeekTimerCb(lv_timer_t* timer) {
    lv_timer_delete(timer);
    g_home_peek_timer = nullptr;
    if (g_home_pager == nullptr || !lv_obj_is_valid(g_home_pager) || g_home_page_index != 0) {
        return;
    }
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, g_home_pager);
    lv_anim_set_exec_cb(&a, HomePeekAnimCb);
    lv_anim_set_values(&a, 0, 28);
    lv_anim_set_duration(&a, 240);
    lv_anim_set_playback_duration(&a, 280);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
    lv_anim_start(&a);
}

void ScheduleHomeFirstPeek() {
    if (g_home_peek_played || g_home_page_index != 0) {
        return;
    }
    g_home_peek_played = true;
    if (g_home_peek_timer != nullptr) {
        lv_timer_delete(g_home_peek_timer);
    }
    g_home_peek_timer = lv_timer_create(HomePeekTimerCb, 420, nullptr);
}

/* 首页状态球采用静态柔和光环（随 AI 状态切换色彩），不在 480×480 QSPI 上跑常驻 30fps
 * transform_scale 离屏缩放动画，把 CPU/PSRAM/总线留给音频、唤醒词与触控。 */
void StartHomeOrbAnim() {}

void StopHomeOrbAnim() {}

void OnAiMic(lv_event_t*);

void RefreshHomeLiveState(const LiveDeviceInfo& info) {
    if (g_home_online_stamp != nullptr && lv_obj_is_valid(g_home_online_stamp)) {
        ui_theme::ApplyPaperStamp(
            g_home_online_stamp,
            info.wifi_connected ? ui_theme::AccentSoft() : ui_theme::BgCardInset(),
            info.wifi_connected ? ui_theme::AccentBorder() : ui_theme::BorderDashed());
    }
    if (g_home_online_label != nullptr && lv_obj_is_valid(g_home_online_label)) {
        SetLabelIfChanged(g_home_online_label, info.wifi_connected ? "在线" : "离线");
        lv_obj_set_style_text_color(
            g_home_online_label,
            info.wifi_connected ? ui_theme::Accent() : ui_theme::TextSecondary(), 0);
    }

    const char* title = "小智正在待命";
    const char* stamp_txt = "待命";
    lv_color_t stamp_bg = ui_theme::AccentSoft();
    lv_color_t stamp_bd = ui_theme::AccentBorder();
    lv_color_t stamp_fg = ui_theme::Accent();
    lv_color_t orb_col = ui_theme::Accent();

    if (info.listening) {
        title = "小智正在聆听…";
        stamp_txt = "聆听中";
        stamp_bg = ui_theme::AccentApricotSoft();
        stamp_bd = ui_theme::AccentApricotBorder();
        stamp_fg = ui_theme::Danger();
        orb_col = ui_theme::Danger();
    } else if (std::strcmp(info.state_text, "回复中") == 0) {
        title = "小智正在回答…";
        stamp_txt = "回答中";
        stamp_bg = ui_theme::TileMistBg();
        stamp_bd = ui_theme::BorderCard();
        stamp_fg = ui_theme::TileMistFg();
        orb_col = ui_theme::TileMistFg();
    } else if (std::strcmp(info.state_text, "连接中") == 0) {
        title = "正在连接云端…";
        stamp_txt = "连接中";
        stamp_bg = ui_theme::AccentApricotSoft();
        stamp_bd = ui_theme::AccentApricotBorder();
        stamp_fg = ui_theme::AccentApricot();
        orb_col = ui_theme::AccentApricot();
    } else if (!info.wifi_connected) {
        title = "网络未连接";
        stamp_txt = "离线";
        stamp_bg = ui_theme::BgCardInset();
        stamp_bd = ui_theme::BorderDashed();
        stamp_fg = ui_theme::TextSecondary();
        orb_col = ui_theme::TextSecondary();
    }

    if (g_home_ai_title != nullptr && lv_obj_is_valid(g_home_ai_title)) {
        SetLabelIfChanged(g_home_ai_title, title);
    }
    if (g_home_orb != nullptr && lv_obj_is_valid(g_home_orb)) {
        lv_obj_set_style_bg_color(g_home_orb, orb_col, 0);
    }
    if (g_home_ring != nullptr && lv_obj_is_valid(g_home_ring)) {
        lv_obj_set_style_bg_color(g_home_ring, stamp_bg, 0);
    }
    if (g_home_ai_stamp != nullptr && lv_obj_is_valid(g_home_ai_stamp)) {
        ui_theme::ApplyPaperStamp(g_home_ai_stamp, stamp_bg, stamp_bd);
    }
    if (g_home_ai_stamp_label != nullptr && lv_obj_is_valid(g_home_ai_stamp_label)) {
        SetLabelIfChanged(g_home_ai_stamp_label, stamp_txt);
        lv_obj_set_style_text_color(g_home_ai_stamp_label, stamp_fg, 0);
    }

    /* 首页磁贴动态角标：计时器剩余时间 / 已开闹钟数 / 音乐状态 */
    if (g_home_badge_timer != nullptr && lv_obj_is_valid(g_home_badge_timer)) {
        const auto ts = TimerApp::GetInstance().Get();
        if (ts.reminding) {
            SetLabelIfChanged(g_home_badge_timer, "时间到");
        } else if (ts.running) {
            SetLabelIfChanged(g_home_badge_timer, TimerApp::Format(ts.remaining_seconds).c_str());
        } else if (ts.active && ts.remaining_seconds != ts.total_seconds) {
            SetLabelIfChanged(g_home_badge_timer, "已暂停");
        } else {
            SetLabelIfChanged(g_home_badge_timer, "");
        }
    }
    if (g_home_badge_alarm != nullptr && lv_obj_is_valid(g_home_badge_alarm)) {
        const auto alarms = AlarmApp::GetInstance().List();
        int en = 0;
        for (const auto& a : alarms) {
            if (a.enabled)
                ++en;
        }
        char buf[24] = "";
        if (en > 0) {
            std::snprintf(buf, sizeof(buf), "%d个", en);
        }
        SetLabelIfChanged(g_home_badge_alarm, buf);
    }
    if (g_home_badge_music != nullptr && lv_obj_is_valid(g_home_badge_music)) {
        const auto st = music::MusicApp::Get().status();
        const char* txt = "";
        if (st == music::Status::kPlaying) {
            txt = "播放中";
        } else if (st == music::Status::kPaused) {
            txt = "已暂停";
        } else if (st == music::Status::kBuffering || st == music::Status::kSearching) {
            txt = "加载中";
        }
        SetLabelIfChanged(g_home_badge_music, txt);
    }
    if (g_home_badge_routine != nullptr && lv_obj_is_valid(g_home_badge_routine)) {
        const std::string rtxt = routine::RoutineApp::GetInstance().HomeBadgeText();
        SetLabelIfChanged(g_home_badge_routine, rtxt.c_str());
    }
}

struct HomeTileSpec {
    const char* icon;
    const char* title;
    const char* page;
    lv_color_t fg;
    lv_color_t bg;
    lv_obj_t** badge_slot;
    bool weather_glyph;
    int icon_id;
};

/* ---------------- 功能按钮矢量图标（原生尺寸绘制，无位图缩放模糊） ---------------- */
void DrawIconLine(lv_obj_t* parent, int ox, int oy, const lv_point_precise_t* pts, int n,
                  lv_color_t col, int width = 9) {
    lv_obj_t* l = lv_line_create(parent);
    Reset(l);
    lv_line_set_points(l, pts, n);
    lv_obj_set_pos(l, ox, oy);
    lv_obj_set_style_line_width(l, width, 0);
    lv_obj_set_style_line_color(l, col, 0);
    lv_obj_set_style_line_rounded(l, true, 0);
}

void DrawIconCircle(lv_obj_t* parent, int x, int y, int d, lv_color_t col, int stroke = 0,
                    bool filled = false) {
    lv_obj_t* c = MakeRect(parent, d, d, filled ? col : lv_color_white(), LV_RADIUS_CIRCLE,
                          filled ? LV_OPA_COVER : LV_OPA_TRANSP);
    lv_obj_set_pos(c, x, y);
    if (stroke > 0) {
        lv_obj_set_style_border_width(c, stroke, 0);
        lv_obj_set_style_border_color(c, col, 0);
        lv_obj_set_style_border_opa(c, LV_OPA_COVER, 0);
    }
}

/* 在 box_px×box_px 图标盒内绘制矢量图标：以原始 120×120 画布为基准整体等比放大，
 * 坐标与线宽同步缩放，图标始终居中并尽量填满盒子。尺寸由调用方传入
 * （对象刚创建时 get_width 依赖 layout 尚未生效）。 */
void DrawBigTileIcon(lv_obj_t* box, int icon_id, lv_color_t fg, int box_px = 144) {
    const double k = static_cast<double>(box_px) / 120.0;
    auto S = [k](double v) { return static_cast<int>(std::lround(v * k)); };
    auto SW = [k](int w) {
        const int s = static_cast<int>(std::lround(w * k));
        return s < 1 ? 1 : s;
    };
    switch (icon_id) {
        case 0: { /* 计时器：表盘 + 指针 + 顶部按钮 */
            static lv_point_precise_t hand1[2];
            static lv_point_precise_t hand2[2];
            hand1[0] = {S(60), S(60)};
            hand1[1] = {S(60), S(30)};
            hand2[0] = {S(60), S(60)};
            hand2[1] = {S(84), S(74)};
            DrawIconCircle(box, S(12), S(12), S(96), fg, SW(9));
            DrawIconLine(box, 0, 0, hand1, 2, fg, SW(9));
            DrawIconLine(box, 0, 0, hand2, 2, fg, SW(9));
            DrawIconCircle(box, S(52), S(2), S(16), fg, 0, true);
            break;
        }
        case 1: { /* 灵感盲盒：五角星 */
            static lv_point_precise_t pts[11];
            for (int i = 0; i <= 10; ++i) {
                const double ang = (-90.0 + i * 36.0) * 3.141592653589793 / 180.0;
                const double r = (i % 2 == 0) ? 52.0 : 22.0;
                pts[i].x = static_cast<lv_value_precise_t>(60.0 * k + r * k * std::cos(ang));
                pts[i].y = static_cast<lv_value_precise_t>(60.0 * k + r * k * std::sin(ang));
            }
            DrawIconLine(box, 0, 0, pts, 11, fg, SW(9));
            break;
        }
        case 2: { /* 日常提醒：铃铛 */
            static const int kDome[9][2] = {
                {26, 78}, {26, 56}, {34, 38}, {48, 28}, {60, 26},
                {72, 28}, {86, 38}, {94, 56}, {94, 78}};
            static lv_point_precise_t dome[9];
            static lv_point_precise_t base[2];
            for (int i = 0; i < 9; ++i) {
                dome[i].x = S(kDome[i][0]);
                dome[i].y = S(kDome[i][1]);
            }
            base[0] = {S(22), S(78)};
            base[1] = {S(98), S(78)};
            DrawIconLine(box, 0, 0, dome, 9, fg, SW(9));
            DrawIconLine(box, 0, 0, base, 2, fg, SW(9));
            DrawIconCircle(box, S(52), S(82), S(16), fg, 0, true);
            DrawIconCircle(box, S(54), S(14), S(12), fg, 0, true);
            break;
        }
        case 3: { /* 闹钟：双铃 + 表盘 + 支脚 */
            static lv_point_precise_t hand1[2];
            static lv_point_precise_t hand2[2];
            static lv_point_precise_t foot1[2];
            static lv_point_precise_t foot2[2];
            hand1[0] = {S(60), S(62)};
            hand1[1] = {S(60), S(36)};
            hand2[0] = {S(60), S(62)};
            hand2[1] = {S(78), S(72)};
            foot1[0] = {S(34), S(102)};
            foot1[1] = {S(24), S(114)};
            foot2[0] = {S(86), S(102)};
            foot2[1] = {S(96), S(114)};
            DrawIconCircle(box, S(16), S(18), S(88), fg, SW(9));
            DrawIconCircle(box, S(8), S(8), S(26), fg, 0, true);
            DrawIconCircle(box, S(86), S(8), S(26), fg, 0, true);
            DrawIconLine(box, 0, 0, hand1, 2, fg, SW(9));
            DrawIconLine(box, 0, 0, hand2, 2, fg, SW(9));
            DrawIconLine(box, 0, 0, foot1, 2, fg, SW(9));
            DrawIconLine(box, 0, 0, foot2, 2, fg, SW(9));
            break;
        }
        case 4: { /* 学写字：铅笔 + 横线 */
            static const int kBody[6][2] = {
                {28, 94}, {40, 94}, {96, 38}, {82, 24}, {26, 80}, {28, 94}};
            static lv_point_precise_t body[6];
            static lv_point_precise_t tip[2];
            static lv_point_precise_t baseline[2];
            for (int i = 0; i < 6; ++i) {
                body[i].x = S(kBody[i][0]);
                body[i].y = S(kBody[i][1]);
            }
            tip[0] = {S(26), S(80)};
            tip[1] = {S(28), S(94)};
            baseline[0] = {S(20), S(110)};
            baseline[1] = {S(104), S(110)};
            DrawIconLine(box, 0, 0, body, 6, fg, SW(8));
            DrawIconLine(box, 0, 0, tip, 2, fg, SW(8));
            DrawIconLine(box, 0, 0, baseline, 2, fg, SW(8));
            break;
        }
        case 5: { /* 在线音乐：双音符 */
            static lv_point_precise_t stem1[2];
            static lv_point_precise_t stem2[2];
            static lv_point_precise_t beam[2];
            stem1[0] = {S(46), S(88)};
            stem1[1] = {S(46), S(26)};
            stem2[0] = {S(98), S(76)};
            stem2[1] = {S(98), S(16)};
            beam[0] = {S(46), S(26)};
            beam[1] = {S(98), S(16)};
            DrawIconLine(box, 0, 0, stem1, 2, fg, SW(9));
            DrawIconLine(box, 0, 0, stem2, 2, fg, SW(9));
            DrawIconLine(box, 0, 0, beam, 2, fg, SW(10));
            DrawIconCircle(box, S(26), S(74), S(26), fg, 0, true);
            DrawIconCircle(box, S(78), S(62), S(26), fg, 0, true);
            break;
        }
        case 6: { /* 天气：太阳 + 云朵 */
            const lv_color_t sun_col = ui_theme::TileButterFg();
            const lv_color_t cloud_col = ui_theme::IsDark() ? fg : lv_color_white();
            DrawIconCircle(box, S(68), S(16), S(38), sun_col, 0, true);
            DrawIconCircle(box, S(24), S(50), S(40), cloud_col, 0, true);
            DrawIconCircle(box, S(50), S(42), S(48), cloud_col, 0, true);
            lv_obj_t* base = MakeRect(box, S(78), S(34), cloud_col, LV_RADIUS_CIRCLE, LV_OPA_COVER);
            lv_obj_set_pos(base, S(18), S(66));
            break;
        }
        case 7: { /* 设置：齿轮 */
            static lv_point_precise_t teeth[8][2];
            DrawIconCircle(box, S(28), S(28), S(64), fg, SW(9));
            DrawIconCircle(box, S(50), S(50), S(20), fg, 0, true);
            for (int i = 0; i < 8; ++i) {
                const double ang = i * 45.0 * 3.141592653589793 / 180.0;
                teeth[i][0].x =
                    static_cast<lv_value_precise_t>(60.0 * k + 34.0 * k * std::cos(ang));
                teeth[i][0].y =
                    static_cast<lv_value_precise_t>(60.0 * k + 34.0 * k * std::sin(ang));
                teeth[i][1].x =
                    static_cast<lv_value_precise_t>(60.0 * k + 52.0 * k * std::cos(ang));
                teeth[i][1].y =
                    static_cast<lv_value_precise_t>(60.0 * k + 52.0 * k * std::sin(ang));
            }
            for (int i = 0; i < 8; ++i) {
                DrawIconLine(box, 0, 0, teeth[i], 2, fg, SW(10));
            }
            break;
        }
        default:
            break;
    }
}

/* 四宫格功能卡标题：真机以 30px 全量字库为基准绕中心等比放大到目标像素（无缺字、不发虚），
 * 模拟器由 FontResolver 按目标像素直接光栅化；单行居中。 */
constexpr int kHomeGridTitlePx = 40;
lv_obj_t* MakeBigTileTitle(lv_obj_t* parent, const char* text, lv_color_t col, int px) {
#ifdef ESP_PLATFORM
    constexpr int kBasePx = 30;
    lv_obj_t* l = MakeLabel(parent, text, BigTileTitleFont(), col);
    const int scale = px * 256 / kBasePx;
    lv_obj_set_style_transform_scale_x(l, scale, 0);
    lv_obj_set_style_transform_scale_y(l, scale, 0);
    lv_obj_set_style_transform_pivot_x(l, LV_PCT(50), 0);
    lv_obj_set_style_transform_pivot_y(l, LV_PCT(50), 0);
#else
    const lv_font_t* f = (g_font_resolver != nullptr) ? g_font_resolver(px) : Body();
    lv_obj_t* l = MakeLabel(parent, text, f, col);
#endif
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    return l;
}

/* 四宫格功能页（第 1、2 页）：每页 2×2 四张功能卡，每张为矢量图标盒 + 大字标题。
 * 图标盒与标题均取当前卡片内尽量大的尺寸：216×194 卡片内放 144×144 居中图标盒 + 40px 标题。
 * 只有 144×144 图标盒是有效点击区，卡片/页面/标题的空白处点击无反应；
 * 且必须由无位移短按触发，滑动切页不会误进入功能。 */
void CreateHomeGridPage(lv_obj_t* parent, const HomeTileSpec* specs, HomeTileTapInfo* infos) {
    constexpr int kPadX = ui_theme::kPagePadX; /* 18 */
    constexpr int kTopY = 42;                  /* 与首页票卡上沿对齐 */
    constexpr int kGap = 12;
    constexpr int kCardW = (ui_theme::kScreenW - kPadX * 2 - kGap) / 2; /* 216 */
    constexpr int kCardH = 194; /* 两行 42..442，底边与首页小智卡对齐，距分页胶囊 6px */
    constexpr int kIconPx = 144;
    constexpr int kIconTop = 3;
    constexpr int kTitleCy = 171; /* 标题视觉中心：图标盒底 147 与卡底 194 之间 */

    for (int i = 0; i < kHomeGridPerPage; ++i) {
        const int col = i % kHomeGridCols;
        const int row = i / kHomeGridCols;
        const HomeTileSpec& spec = specs[i];

        lv_obj_t* card = MakeCard(parent, kCardW, kCardH, ui_theme::kRadiusHero);
        lv_obj_set_pos(card, kPadX + col * (kCardW + kGap), kTopY + row * (kCardH + kGap));
        if (ui_theme::IsDark()) {
            lv_obj_set_style_bg_color(card, ui_theme::BgTileCard(), 0);
            lv_obj_set_style_border_color(card, ui_theme::BorderTileCard(), 0);
        }

        const lv_color_t box_bg = ui_theme::IsDark() ? ui_theme::TileDarkIconBg() : spec.bg;
        const lv_color_t icon_fg = ui_theme::IsDark() ? ui_theme::TileDarkIconFg() : spec.fg;
        lv_obj_t* icon_box = MakeRect(card, kIconPx, kIconPx, box_bg, ui_theme::kRadiusHero);
        lv_obj_align(icon_box, LV_ALIGN_TOP_MID, 0, kIconTop);
        DrawBigTileIcon(icon_box, spec.icon_id, icon_fg, kIconPx);
        EnableClick(icon_box, nullptr);
        lv_obj_add_event_cb(icon_box, OnHomeBigTilePointer, LV_EVENT_PRESSED, &infos[i]);
        lv_obj_add_event_cb(icon_box, OnHomeBigTilePointer, LV_EVENT_RELEASED, &infos[i]);
        lv_obj_add_event_cb(icon_box, OnHomeBigTilePointer, LV_EVENT_PRESS_LOST, &infos[i]);

        lv_obj_t* title = MakeBigTileTitle(card, spec.title, ui_theme::TextPrimary(), kHomeGridTitlePx);
        lv_obj_set_width(title, kCardW - 8);
        const int line_h = lv_font_get_line_height(lv_obj_get_style_text_font(title, LV_PART_MAIN));
        lv_obj_align(title, LV_ALIGN_TOP_MID, 0, kTitleCy - line_h / 2);

        if (spec.badge_slot != nullptr) {
            const lv_color_t badge_fg = ui_theme::IsDark() ? ui_theme::Accent() : spec.fg;
            lv_obj_t* badge = MakeText(card, "", badge_fg, TextSize::kBody, false);
            lv_obj_align(badge, LV_ALIGN_TOP_RIGHT, -8, 6);
            *(spec.badge_slot) = badge;
        }
    }
}

/* 第 0 页：全屏小智首页（票据主卡 + 小智待命胶囊），不含状态栏（由外层共享）。
 * 480×480 圆角屏：主卡 444×268（上半区 184 留给 78px 大时钟 + 加高天气卡，
 * 下半票根区 84 放 26px 日期/星期 + 108×50 大印章），
 * 下方小智卡片压矮为 444×122（圆环/标题 24px/印章/箭头垂直居中）。 */
void CreateHomeHeroPage(lv_obj_t* parent) {
    constexpr int kHeroX = ui_theme::kPagePadX;
    constexpr int kHeroY = 42;
    constexpr int kHeroW = ui_theme::kScreenW - kHeroX * 2; /* 444 */
    constexpr int kHeroH = 268;
    constexpr int kHeroDividerY = 184;
    constexpr int kWeatherW = 184;
    constexpr int kWeatherH = 132;

    lv_obj_t* hero = MakeCard(parent, kHeroW, kHeroH, ui_theme::kRadiusHero);
    lv_obj_set_pos(hero, kHeroX, kHeroY);

    /* 左侧超大时钟数字（76px，真机由 48px Montserrat 等比放大，锚点左上避免偏移）。
     * 76px 下 "00:00" 最宽约 220px，与右侧天气卡仍留 ~14px 间隙；
     * 上半区 0..184 中心在 y=92：真机墨迹中心 ≈ y0 + 26*s，取 y0=52 视觉居中。 */
    lv_obj_t* clock = MakeDigits(hero, "--:--", ui_theme::TextPrimary(), 76, 0, 0);
    lv_obj_align(clock, LV_ALIGN_TOP_LEFT, 14, 52);

    /* 右侧柔和天气内嵌卡（点击进天气页，高 132 与时钟区域协调）：
     * 城市 20px、图标 52px、温度 40px、描述 20px */
    lv_obj_t* weather = MakeRect(hero, kWeatherW, kWeatherH, ui_theme::BgCardCool(),
                                 ui_theme::kRadiusInset);
    lv_obj_set_style_border_width(weather, ui_theme::kBorderW, 0);
    lv_obj_set_style_border_color(weather, ui_theme::BorderCard(), 0);
    lv_obj_set_style_border_opa(weather, LV_OPA_COVER, 0);
    lv_obj_align(weather, LV_ALIGN_TOP_RIGHT, -12, 26);
    EnableClick(weather, OnNavTo, const_cast<char*>("weather"));

    g_home_weather_city = MakeStatusText(weather, "实时天气", ui_theme::TextSecondary());
    lv_obj_set_width(g_home_weather_city, 104);
    lv_label_set_long_mode(g_home_weather_city, LV_LABEL_LONG_DOT);
    lv_obj_align(g_home_weather_city, LV_ALIGN_TOP_LEFT, 10, 10);

    g_home_weather_icon = CreateWeatherGlyphSlot(weather, kHomeWeatherIconPx);
    lv_obj_align(g_home_weather_icon, LV_ALIGN_TOP_RIGHT, -8, 8);
    SetWeatherGlyph(g_home_weather_icon, 1, kHomeWeatherIconPx);

    g_home_weather_temp = MakeDigits(weather, "--°", ui_theme::TextPrimary(), 40, 0, 100);
    lv_obj_align(g_home_weather_temp, LV_ALIGN_BOTTOM_LEFT, 12, -16);

    g_home_weather_desc = MakeStatusText(weather, "点击查看", ui_theme::TextSecondary());
    lv_obj_set_width(g_home_weather_desc, 92);
    lv_obj_set_style_text_align(g_home_weather_desc, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_long_mode(g_home_weather_desc, LV_LABEL_LONG_DOT);
    lv_obj_align(g_home_weather_desc, LV_ALIGN_BOTTOM_RIGHT, -10, -18);

    /* 票据中间虚线分隔 + 两侧半圆模切缺口 */
    static const lv_point_precise_t kHomeDividerPts[2] = {{12, 0}, {kHeroW - 12, 0}};
    AddTicketDivider(hero, parent, kHeroX, kHeroY, kHeroW, kHeroDividerY,
                     ui_theme::NotchAtY(kHeroY + kHeroDividerY), kHomeDividerPts);

    /* 底部票根区（184..268，中心 y=226，相对 hero 中心 134 偏移 +92）：
     * 左侧 26px 主题强调色日期/星期，右侧 108×50 在线状态纸印章（26px） */
    lv_obj_t* date = MakeHomeTextPx(hero, "--月--日 · --", ui_theme::Accent(), kHomeDatePx, 0, 50);
    lv_obj_align(date, LV_ALIGN_LEFT_MID, 20, 95);
    RegisterClock(clock, date);
    RefreshClocks(true);

    g_home_online_stamp = MakeRect(hero, 108, 50, ui_theme::AccentSoft(), LV_RADIUS_CIRCLE);
    ui_theme::ApplyPaperStamp(g_home_online_stamp, ui_theme::AccentSoft(),
                              ui_theme::AccentBorder());
    lv_obj_align(g_home_online_stamp, LV_ALIGN_RIGHT_MID, -16, 92);
    g_home_online_label =
        MakeHomeTextPx(g_home_online_stamp, "在线", ui_theme::Accent(), kHomeStampPx, 50, 50);
    lv_obj_center(g_home_online_label);
    lv_obj_set_style_translate_y(g_home_online_label, 4, 0);

    /* ---------- 小智待命胶囊（y=320..442, 444×122） ---------- */
    lv_obj_t* ai = MakeCard(parent, kHeroW, 122, ui_theme::kRadiusHero);
    lv_obj_set_pos(ai, kHeroX, 320);
    EnableClick(ai, OnNavTo, const_cast<char*>("ai"));

    g_home_ring = MakeRect(ai, 92, 92, ui_theme::AccentSoft(), LV_RADIUS_CIRCLE);
    lv_obj_align(g_home_ring, LV_ALIGN_LEFT_MID, 20, 0);
    g_home_orb = MakeRect(g_home_ring, 42, 42, ui_theme::Accent(), LV_RADIUS_CIRCLE);
    lv_obj_center(g_home_orb);

    g_home_ai_title = MakeHomeAiTitle(ai, "小智正在待命", ui_theme::TextPrimary());
    lv_obj_set_width(g_home_ai_title, 220);
    lv_label_set_long_mode(g_home_ai_title, LV_LABEL_LONG_DOT);
    lv_obj_align(g_home_ai_title, LV_ALIGN_LEFT_MID, 122, 0);

    g_home_ai_stamp = MakeRect(ai, 92, 44, ui_theme::AccentSoft(), LV_RADIUS_CIRCLE);
    ui_theme::ApplyPaperStamp(g_home_ai_stamp, ui_theme::AccentSoft(), ui_theme::AccentBorder());
    lv_obj_align(g_home_ai_stamp, LV_ALIGN_RIGHT_MID, -52, 0);
    EnableClick(g_home_ai_stamp, OnAiMic, nullptr);
    lv_obj_clear_flag(g_home_ai_stamp, LV_OBJ_FLAG_EVENT_BUBBLE);
    g_home_ai_stamp_label = MakeStatusText(g_home_ai_stamp, "待命", ui_theme::Accent());
    lv_obj_center(g_home_ai_stamp_label);
    lv_obj_set_style_translate_y(g_home_ai_stamp_label, 4, 0);

    lv_obj_t* ai_chev = MakeScaled(ai, MATERIAL_SYMBOLS_KEYBOARD_ARROW_RIGHT,
                                   &font_material_symbols_30_4, ui_theme::Accent(),
                                   28 * 256 / 30, true);
    lv_obj_align(ai_chev, LV_ALIGN_RIGHT_MID, -12, 0);
}

void CreateHomePage(lv_obj_t* parent) {
    AddBackground(parent);

    /* ---------- 首页分页容器（第 0 页小智首页，第 1、2 页四宫格功能页） ---------- */
    g_home_pager = lv_obj_create(parent);
    Reset(g_home_pager);
    lv_obj_set_pos(g_home_pager, 0, 0);
    lv_obj_set_size(g_home_pager, ui_theme::kScreenW, ui_theme::kScreenH);
    lv_obj_add_flag(g_home_pager, LV_OBJ_FLAG_CLICKABLE);
    /* 关闭原生滚动/惯性：只由 LV_EVENT_GESTURE 程序化切页，一次手势严格一页 */
    lv_obj_clear_flag(g_home_pager, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(g_home_pager, LV_OBJ_FLAG_SCROLL_MOMENTUM);
    lv_obj_clear_flag(g_home_pager, LV_OBJ_FLAG_SCROLL_ELASTIC);
    /* 截断滚动链：否则 LVGL 会继续向上找可滚动的页面容器并产生弹性滚动 */
    lv_obj_clear_flag(g_home_pager, LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_clear_flag(g_home_pager, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_set_scroll_snap_x(g_home_pager, LV_SCROLL_SNAP_START);
    lv_obj_set_scrollbar_mode(g_home_pager, LV_SCROLLBAR_MODE_OFF);

    auto make_pager_page = [&]() {
        lv_obj_t* page = lv_obj_create(g_home_pager);
        Reset(page);
        lv_obj_set_size(page, ui_theme::kScreenW, ui_theme::kScreenH);
        lv_obj_add_flag(page, LV_OBJ_FLAG_CLICKABLE);
        /* GESTURE_BUBBLE 关闭：手势事件最终落在本页，交给 OnHomePagerGesture */
        lv_obj_clear_flag(page, LV_OBJ_FLAG_GESTURE_BUBBLE);
        lv_obj_add_event_cb(page, OnHomePagerPress, LV_EVENT_PRESSED, nullptr);
        lv_obj_add_event_cb(page, OnHomePagerGesture, LV_EVENT_GESTURE, nullptr);
        return page;
    };

    /* 第 0 页：全屏小智首页 */
    lv_obj_t* hero_page = make_pager_page();
    lv_obj_set_pos(hero_page, 0, 0);
    CreateHomeHeroPage(hero_page);

    /* 第 1、2 页：四宫格功能按钮（每页 2×2 四个），顺序与之前六宫格 + 天气/设置一致 */
    const HomeTileSpec tiles[kHomeTileTotal] = {
        {MATERIAL_SYMBOLS_SCHEDULE, "计时器", "timer", ui_theme::TileApricotFg(),
         ui_theme::TileApricotBg(), &g_home_badge_timer, false, 0},
        {MATERIAL_SYMBOLS_STAR, "灵感盲盒", "ideabox", ui_theme::TileMistFg(),
         ui_theme::TileMistBg(), nullptr, false, 1},
        {MATERIAL_SYMBOLS_NOTIFICATIONS, "日常提醒", "routine", ui_theme::TileSageFg(),
         ui_theme::TileSageBg(), &g_home_badge_routine, false, 2},
        {MATERIAL_SYMBOLS_ALARM, "闹钟", "alarm", ui_theme::TileButterFg(),
         ui_theme::TileButterBg(), &g_home_badge_alarm, false, 3},
        {MATERIAL_SYMBOLS_EDIT_SQUARE, "学写字", "hanzi", ui_theme::TileEucalyptusFg(),
         ui_theme::TileEucalyptusBg(), nullptr, false, 4},
        {MATERIAL_SYMBOLS_MUSIC_NOTE, "在线音乐", "music", ui_theme::TileMintFg(),
         ui_theme::TileMintBg(), &g_home_badge_music, false, 5},
        {MATERIAL_SYMBOLS_BRIGHTNESS_6, "天气", "weather", ui_theme::TileMistFg(),
         ui_theme::TileMistBg(), nullptr, true, 6},
        {MATERIAL_SYMBOLS_SETTINGS, "设置", "settings", ui_theme::TileSageFg(),
         ui_theme::TileSageBg(), nullptr, false, 7},
    };
    for (int p = 0; p + 1 < kHomePageCount; ++p) {
        lv_obj_t* page = make_pager_page();
        lv_obj_set_pos(page, (p + 1) * ui_theme::kScreenW, 0);
        const int base = p * kHomeGridPerPage;
        for (int j = 0; j < kHomeGridPerPage; ++j) {
            g_home_tile_info[base + j].page = tiles[base + j].page;
            g_home_tile_info[base + j].index = p + 1; /* 所在分页号，切页途中/之后屏蔽点击 */
        }
        CreateHomeGridPage(page, &tiles[base], &g_home_tile_info[base]);
    }

    /* ---------- 共享顶部状态栏（浮于分页容器之上，所有页统一显示） ---------- */
    CreateStatusBar(parent, true);

    /* ---------- 底部分页圆点（3 个：首页 + 两组四宫格，点击可直达对应页） ---------- */
    lv_obj_t* nav_hint =
        MakeRect(parent, 68, 28, ui_theme::BgCard(), LV_RADIUS_CIRCLE, LV_OPA_90);
    lv_obj_align(nav_hint, LV_ALIGN_BOTTOM_MID, 0, -4);
    for (int i = 0; i < kHomePageCount; ++i) {
        g_home_dot[i] = MakeRect(nav_hint, 8, 8, ui_theme::BorderStrong(), LV_RADIUS_CIRCLE);
        EnableClick(g_home_dot[i], OnHomePagerDotClick,
                    reinterpret_cast<void*>(static_cast<intptr_t>(i)));
    }

    int initial_page = 0;
#ifndef ESP_PLATFORM
    if (const char* hp = std::getenv("XZS_HOME_PAGE"); hp != nullptr) {
        const int p = std::atoi(hp);
        if (p >= 0 && p < kHomePageCount) {
            initial_page = p;
        }
    }
#endif
    ScrollHomeToPage(initial_page, false);

    StartHomeOrbAnim();
    WeatherRender();
    RefreshHomeLiveState(QueryDeviceInfo());
    ScheduleHomeFirstPeek();
}

/* ================= 全部功能菜单 ================= */
void CreateLauncherPage(lv_obj_t* parent) {
    AddBackground(parent);
    CreateStatusBar(parent);
    CreateHeader(parent, "全部功能");

    struct Item {
        const char* icon;
        const char* title;
        const char* sub;
        const char* page;
        lv_color_t color;
        lv_color_t soft;
    };
    const Item items[6] = {
        {MATERIAL_SYMBOLS_CHAT_BUBBLE, "AI 对话", "语音与快捷问答", "ai", ui_theme::TileSageFg(),
         ui_theme::TileSageBg()},
        {MATERIAL_SYMBOLS_SCHEDULE, "计时器", "倒计时与任务提醒", "timer",
         ui_theme::TileApricotFg(), ui_theme::TileApricotBg()},
        {MATERIAL_SYMBOLS_ALARM, "闹钟", "精准定时与重复", "alarm", ui_theme::TileButterFg(),
         ui_theme::TileButterBg()},
        {MATERIAL_SYMBOLS_BRIGHTNESS_6, "天气", "实时与四天预报", "weather", ui_theme::TileMistFg(),
         ui_theme::TileMistBg()},
        {MATERIAL_SYMBOLS_MUSIC_NOTE, "在线音乐", "搜索播放与音量", "music", ui_theme::TileMintFg(),
         ui_theme::TileMintBg()},
        {MATERIAL_SYMBOLS_EDIT_SQUARE, "学写字", "笔顺演示与描红", "hanzi",
         ui_theme::TileEucalyptusFg(), ui_theme::TileEucalyptusBg()},
    };
    for (int i = 0; i < 6; ++i) {
        const int col = i % 2;
        const int row = i / 2;
        constexpr int margin_x = ui_theme::kPagePadX;
        constexpr int card_w = (ui_theme::kScreenW - margin_x * 2 - ui_theme::kGridGapX) / 2;
        constexpr int card_h = 94;
        lv_obj_t* card = MakeCard(parent, card_w, card_h, ui_theme::kRadiusCard);
        lv_obj_set_pos(card, margin_x + col * (card_w + ui_theme::kGridGapX), 92 + row * 104);
        EnableClick(card, OnNavTo, const_cast<char*>(items[i].page));

        lv_obj_t* ib = MakeRect(card, 44, 44, items[i].soft, ui_theme::kRadiusTileIcon);
        lv_obj_align(ib, LV_ALIGN_LEFT_MID, 14, 0);
        lv_obj_t* ic = MakeIcon20(ib, items[i].icon, items[i].color);
        lv_obj_center(ic);

        lv_obj_t* t =
            MakeText(card, items[i].title, ui_theme::TextPrimary(), TextSize::kBody, false);
        lv_obj_align(t, LV_ALIGN_TOP_LEFT, 68, 18);
        lv_obj_t* s =
            MakeText(card, items[i].sub, ui_theme::TextSecondary(), TextSize::kSmall, false);
        lv_obj_set_width(s, card_w - 76);
        lv_label_set_long_mode(s, LV_LABEL_LONG_DOT);
        lv_obj_align(s, LV_ALIGN_BOTTOM_LEFT, 68, -18);
    }

    /* 底部安全区系统设置入口（左右内缩 64px 避开 48px 物理圆角） */
    lv_obj_t* set_btn = MakeCard(parent, 352, 46, ui_theme::kRadiusPill);
    lv_obj_set_pos(set_btn, 64, 408);
    EnableClick(set_btn, OnNavTo, const_cast<char*>("settings"));
    lv_obj_t* sic = MakeIcon20(set_btn, MATERIAL_SYMBOLS_SETTINGS, ui_theme::AccentForest());
    lv_obj_align(sic, LV_ALIGN_CENTER, -48, 0);
    lv_obj_t* st = MakeText(set_btn, "系统设置", ui_theme::TextPrimary(), TextSize::kBody, true);
    lv_obj_align(st, LV_ALIGN_CENTER, 12, 0);
}

/* ================= AI 对话 ================= */
lv_obj_t* g_ai_log = nullptr;
lv_obj_t* g_ai_pill = nullptr;
lv_obj_t* g_ai_pill_label = nullptr;
lv_obj_t* g_ai_mic_btn = nullptr;
lv_obj_t* g_ai_mic_icon = nullptr;
std::mutex g_ai_chat_mutex;
std::vector<std::pair<std::string, std::string>> g_ai_chat_queue;
std::vector<std::pair<std::string, std::string>> g_ai_chat_history;
unsigned g_ai_chat_revision = 0;
unsigned g_ai_seen_chat_revision = 0;
std::string g_idea_ai_latest_line;
unsigned g_idea_ai_latest_rev = 0;
std::vector<std::string> g_ai_echo_pending;
constexpr size_t kAiMaxBubbles = 32;

std::string AiTrim(const std::string& value) {
    size_t begin = 0;
    while (begin < value.size() && std::isspace(static_cast<unsigned char>(value[begin]))) {
        ++begin;
    }
    size_t end = value.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1]))) {
        --end;
    }
    return value.substr(begin, end - begin);
}

void AiEnqueueChat(const char* role, const std::string& text) {
    if (role == nullptr || text.empty()) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_ai_chat_mutex);
    if (std::strcmp(role, "user") == 0) {
        for (auto it = g_ai_echo_pending.begin(); it != g_ai_echo_pending.end(); ++it) {
            if (*it == text) {
                g_ai_echo_pending.erase(it);
                return;
            }
        }
    }
    g_ai_chat_queue.emplace_back(role, text);
    g_ai_chat_history.emplace_back(role, text);
    if (g_ai_chat_queue.size() > kAiMaxBubbles) {
        g_ai_chat_queue.erase(g_ai_chat_queue.begin(),
                              g_ai_chat_queue.begin() + (g_ai_chat_queue.size() - kAiMaxBubbles));
    }
    if (g_ai_chat_history.size() > kAiMaxBubbles) {
        g_ai_chat_history.erase(
            g_ai_chat_history.begin(),
            g_ai_chat_history.begin() + (g_ai_chat_history.size() - kAiMaxBubbles));
    }
    if (std::strcmp(role, "assistant") == 0) {
        g_idea_ai_latest_line = text;
        ++g_idea_ai_latest_rev;
    }
    ++g_ai_chat_revision;
}

/* ================= AI 对话消息排版 =================
 * 正文目标字号 40px：模拟器由 FontResolver 直接按 40px 光栅化；
 * 真机内置全量中文点阵最大只有 30px，超出部分以 30px 字库做 transform 等比放大，
 * 并按缩放比例反推基准换行宽度、换算视觉高度，保证 40px 下每行 8 个汉字、气泡与文字精确贴合。 */
constexpr int kAiRowW = 440;
constexpr int kAiAvatarPx = 44;
constexpr int kAiAvatarGap = 10;
constexpr int kAiBubbleW = 372;
constexpr int kAiBubblePadH = 16;
constexpr int kAiBubblePadV = 18;
constexpr int kAiTextW = kAiBubbleW - kAiBubblePadH * 2; /* 340 → 40px 每行 8 个汉字 */
constexpr int kAiSysPillW = 360;
constexpr int kAiSysPadH = 16;
constexpr int kAiSysPadV = 16;
constexpr int kAiSysTextW = kAiSysPillW - kAiSysPadH * 2; /* 328 → 每行 8 个汉字 */
constexpr int kAiBodyPx = 40;
constexpr int kAiBasePx = 30;

/* 头像内「智/我」：30px 原生字库，44px 头像内居中 */
const lv_font_t* AiAvatarFont() {
#ifdef ESP_PLATFORM
    return BigTileTitleFont();
#else
    return (g_font_resolver != nullptr) ? g_font_resolver(kAiBasePx) : Body();
#endif
}

/* 在已设好内边距的 parent 内创建消息正文标签：
 * text_h_out 输出正文视觉高度（撑开气泡），line_h_out 输出单行视觉行高（头像对齐用）。 */
lv_obj_t* AiCreateBodyLabel(lv_obj_t* parent, const char* text, lv_color_t color, int text_w,
                            int* text_h_out, int* line_h_out) {
#ifdef ESP_PLATFORM
    const lv_font_t* font = BigTileTitleFont(); /* 30px 全量字库 */
    const int scale = kAiBodyPx * 256 / kAiBasePx;
    const int base_w = (text_w * kAiBasePx + kAiBodyPx - 1) / kAiBodyPx;
    lv_point_t sz{0, 0};
    lv_text_get_size(&sz, text, font, 0, 0, base_w, LV_TEXT_FLAG_NONE);
    lv_obj_t* label = MakeLabel(parent, text, font, color);
    lv_obj_set_width(label, base_w);
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_transform_scale_x(label, scale, 0);
    lv_obj_set_style_transform_scale_y(label, scale, 0);
    lv_obj_set_style_transform_pivot_x(label, 0, 0);
    lv_obj_set_style_transform_pivot_y(label, 0, 0);
    if (text_h_out != nullptr) {
        *text_h_out = (sz.y * scale + 255) >> 8;
    }
    if (line_h_out != nullptr) {
        *line_h_out = (lv_font_get_line_height(font) * scale + 255) >> 8;
    }
    return label;
#else
    const lv_font_t* font = (g_font_resolver != nullptr) ? g_font_resolver(kAiBodyPx) : Body();
    lv_point_t sz{0, 0};
    lv_text_get_size(&sz, text, font, 0, 0, text_w, LV_TEXT_FLAG_NONE);
    lv_obj_t* label = MakeLabel(parent, text, font, color);
    lv_obj_set_width(label, text_w);
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    if (text_h_out != nullptr) {
        *text_h_out = sz.y;
    }
    if (line_h_out != nullptr) {
        *line_h_out = lv_font_get_line_height(font);
    }
    return label;
#endif
}

void AiAddBubble(const char* role, const std::string& text) {
    if (g_ai_log == nullptr || !lv_obj_is_valid(g_ai_log)) {
        return;
    }
    const bool user = std::strcmp(role, "user") == 0;
    const bool sys = std::strcmp(role, "system") == 0;

    /* 每条消息放在 440px 全宽行容器里，左右配 44×44 纸感头像（「智」/「我」） */
    lv_obj_t* row = lv_obj_create(g_ai_log);
    Reset(row);
    lv_obj_set_width(row, kAiRowW);
    lv_obj_set_height(row, LV_SIZE_CONTENT);

    if (sys) {
        lv_obj_t* pill =
            MakeRect(row, kAiSysPillW, 10, ui_theme::BgCardInset(), ui_theme::kRadiusInset);
        lv_obj_set_style_border_width(pill, ui_theme::kBorderW, 0);
        lv_obj_set_style_border_color(pill, ui_theme::BorderCard(), 0);
        lv_obj_set_style_border_opa(pill, LV_OPA_COVER, 0);
        lv_obj_set_style_pad_hor(pill, kAiSysPadH, 0);
        lv_obj_set_style_pad_ver(pill, kAiSysPadV, 0);
        lv_obj_align(pill, LV_ALIGN_TOP_MID, 0, 0);
        int text_h = 0;
        lv_obj_t* label = AiCreateBodyLabel(pill, text.c_str(), ui_theme::TextSecondary(),
                                            kAiSysTextW, &text_h, nullptr);
        lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_height(pill, text_h + kAiSysPadV * 2);
        return;
    }

    lv_obj_t* avatar =
        MakeRect(row, kAiAvatarPx, kAiAvatarPx, user ? ui_theme::TileMistBg() : ui_theme::AccentForestSoft(),
                 ui_theme::kRadiusControl);
    lv_obj_set_style_border_width(avatar, ui_theme::kBorderW, 0);
    lv_obj_set_style_border_color(
        avatar, user ? ui_theme::BorderCard() : ui_theme::AccentForestBorder(), 0);
    lv_obj_set_style_border_opa(avatar, LV_OPA_COVER, 0);

    lv_obj_t* bubble = MakeRect(row, kAiBubbleW, 10,
                                user ? ui_theme::AccentForestSoft() : ui_theme::BgCard(), 22);
    lv_obj_set_style_border_width(bubble, ui_theme::kBorderW, 0);
    lv_obj_set_style_border_color(
        bubble, user ? ui_theme::AccentForestBorder() : ui_theme::BorderCard(), 0);
    lv_obj_set_style_border_opa(bubble, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_hor(bubble, kAiBubblePadH, 0);
    lv_obj_set_style_pad_ver(bubble, kAiBubblePadV, 0);
    lv_obj_align(bubble, user ? LV_ALIGN_TOP_RIGHT : LV_ALIGN_TOP_LEFT,
                 user ? -(kAiAvatarPx + kAiAvatarGap) : (kAiAvatarPx + kAiAvatarGap), 0);

    int text_h = 0;
    int line_h = 0;
    AiCreateBodyLabel(bubble, text.c_str(), ui_theme::TextPrimary(), kAiTextW, &text_h, &line_h);
    lv_obj_set_height(bubble, text_h + kAiBubblePadV * 2);

    /* 头像与其内文字对齐气泡第一行文字（行盒）中心，而不是顶对齐气泡上沿 */
    const int avatar_y = kAiBubblePadV + (line_h - kAiAvatarPx) / 2;
    lv_obj_align(avatar, user ? LV_ALIGN_TOP_RIGHT : LV_ALIGN_TOP_LEFT, 0, avatar_y);
    lv_obj_t* av_lbl = MakeLabel(avatar, user ? "我" : "智", AiAvatarFont(),
                                 user ? ui_theme::TileMistFg() : ui_theme::AccentForest());
    lv_obj_center(av_lbl);
}

void AiDrainChatQueue() {
    const UiManager& ui = UiManager::GetInstance();
    if (!ui.IsPageVisible() || ui.CurrentPageId() != "ai" || g_ai_log == nullptr ||
        !lv_obj_is_valid(g_ai_log)) {
        return;
    }
    std::vector<std::pair<std::string, std::string>> pending;
    {
        std::lock_guard<std::mutex> lock(g_ai_chat_mutex);
        if (g_ai_chat_revision == g_ai_seen_chat_revision) {
            return;
        }
        pending.swap(g_ai_chat_queue);
        g_ai_seen_chat_revision = g_ai_chat_revision;
    }
    const bool at_bottom = lv_obj_get_scroll_bottom(g_ai_log) <= 16;
    for (const auto& item : pending) {
        AiAddBubble(item.first.c_str(), item.second);
    }
    while (lv_obj_get_child_count(g_ai_log) > kAiMaxBubbles) {
        lv_obj_delete(lv_obj_get_child(g_ai_log, 0));
    }
    if (at_bottom) {
        lv_obj_scroll_to_y(g_ai_log, LV_COORD_MAX, LV_ANIM_OFF);
    }
}

void AiUpdateStatus(const LiveDeviceInfo& info) {
    const UiManager& ui = UiManager::GetInstance();
    if (!ui.IsPageVisible() || ui.CurrentPageId() != "ai") {
        return;
    }
    const bool active = info.busy || info.listening;
    const lv_color_t pill_bg = info.listening
                                   ? ui_theme::Danger()
                                   : (active ? ui_theme::AccentForest() : ui_theme::HeaderChipBg());
    const lv_opa_t pill_opa =
        active ? static_cast<lv_opa_t>(LV_OPA_COVER) : ui_theme::kHeaderChipOpa;
    const lv_color_t pill_bd =
        info.listening ? ui_theme::Danger()
                       : (active ? ui_theme::AccentForest() : ui_theme::AccentForestBorder());
    const lv_color_t pill_fg = active ? ui_theme::TextInverse() : ui_theme::AccentForest();

    if (g_ai_pill_label != nullptr && lv_obj_is_valid(g_ai_pill_label)) {
        SetLabelIfChanged(g_ai_pill_label, info.state_text);
        lv_obj_set_style_text_color(g_ai_pill_label, pill_fg, 0);
    }
    if (g_ai_pill != nullptr && lv_obj_is_valid(g_ai_pill)) {
        lv_obj_set_style_bg_color(g_ai_pill, pill_bg, 0);
        lv_obj_set_style_bg_opa(g_ai_pill, pill_opa, 0);
        lv_obj_set_style_border_color(g_ai_pill, pill_bd, 0);
    }
    if (g_ai_mic_btn != nullptr && lv_obj_is_valid(g_ai_mic_btn)) {
        const lv_color_t bg = info.listening
                                  ? ui_theme::Danger()
                                  : (info.busy ? ui_theme::TileMistFg() : ui_theme::AccentForest());
        lv_obj_set_style_bg_color(g_ai_mic_btn, bg, 0);
    }
    if (g_ai_mic_icon != nullptr && lv_obj_is_valid(g_ai_mic_icon)) {
        SetLabelIfChanged(g_ai_mic_icon,
                          info.listening ? MATERIAL_SYMBOLS_MIC : MATERIAL_SYMBOLS_MIC_OFF);
        lv_obj_set_style_text_color(g_ai_mic_icon, ui_theme::TextInverse(), 0);
    }
}

void AiSubmitText(const std::string& raw) {
    const std::string text = AiTrim(raw);
    if (text.empty()) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_ai_chat_mutex);
        if (g_ai_echo_pending.size() >= 8) {
            g_ai_echo_pending.erase(g_ai_echo_pending.begin());
        }
        g_ai_echo_pending.push_back(text);
    }
    AiEnqueueChat("user", text);

    bool sent = false;
#ifdef ESP_PLATFORM
    sent = Application::GetInstance().AskText(text);
#else
    sent = XzClient::Get().SendText(text);
#endif
    if (!sent) {
        AiEnqueueChat("system", "发送失败：云端尚未连接，请检查网络。");
    }
    AiDrainChatQueue();
}

void OnAiChip(lv_event_t* e) {
    const char* text = static_cast<const char*>(lv_event_get_user_data(e));
    if (text != nullptr) {
        AiSubmitText(text);
    }
}

void OnAiMic(lv_event_t*) {
    static uint32_t last_ms = 0;
    const uint32_t now = lv_tick_get();
    if (last_ms != 0 && (now - last_ms) < 350) {
        return;
    }
    last_ms = now;
#ifdef ESP_PLATFORM
    Application::GetInstance().ToggleChatState();
#else
    if (!XzClient::Get().IsConnected()) {
        AiEnqueueChat("system", XzClient::Get().IsConnecting()
                                    ? "云端正在连接，请稍后再说。"
                                    : "云端尚未连接，请先在 SIM 控制台连接云端。");
    } else {
        AiEnqueueChat("system", "PC 模拟器无上行麦克风，请点下方快捷指令测试对话。");
    }
    AiDrainChatQueue();
#endif
}

void CreateAiPage(lv_obj_t* parent) {
    AddBackground(parent);
    CreateStatusBar(parent);

    lv_obj_t* back = MakeBackButton(parent, OnBack);
    lv_obj_set_pos(back, ui_theme::kPagePadX, 46);
    lv_obj_t* title =
        MakeHeaderTitle(parent, "AI 对话", ui_theme::TextStatusBar());
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, kHeaderTitleY);

    /* 右上角状态印章胶囊（待命半透薄荷白 / 对话中森林绿实底，点击也可快捷启停对话） */
    g_ai_pill = MakeRect(parent, 74, 30, ui_theme::HeaderChipBg(), ui_theme::kRadiusPill,
                         ui_theme::kHeaderChipOpa);
    lv_obj_set_style_border_width(g_ai_pill, ui_theme::kBorderW, 0);
    lv_obj_set_style_border_color(g_ai_pill, ui_theme::AccentForestBorder(), 0);
    lv_obj_set_style_border_opa(g_ai_pill, LV_OPA_COVER, 0);
    lv_obj_set_pos(g_ai_pill, ui_theme::kScreenW - ui_theme::kPagePadX - 74, 49);
    EnableClick(g_ai_pill, OnAiMic, nullptr);
    g_ai_pill_label = MakeText(g_ai_pill, "待命", ui_theme::AccentForest(), TextSize::kSmall, true);
    lv_obj_center(g_ai_pill_label);

    g_ai_log = lv_obj_create(parent);
    Reset(g_ai_log);
    lv_obj_set_pos(g_ai_log, ui_theme::kPagePadX, 92);
    lv_obj_set_size(g_ai_log, ui_theme::kScreenW - ui_theme::kPagePadX * 2, 304);
    lv_obj_add_flag(g_ai_log, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(g_ai_log, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(g_ai_log, LV_OBJ_FLAG_SCROLL_MOMENTUM);
    lv_obj_set_scroll_dir(g_ai_log, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(g_ai_log, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_flex_flow(g_ai_log, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(g_ai_log, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_gap(g_ai_log, 12, 0);
    lv_obj_set_style_pad_top(g_ai_log, 4, 0);
    lv_obj_set_style_pad_bottom(g_ai_log, 8, 0);

    /* 底部操作区：纯白胶囊快捷指令 + 森林绿语音按钮（安全避开底部 48px 物理圆角） */
    static const char* kChips[3] = {"今天天气", "放首音乐", "教我写字"};
    for (int i = 0; i < 3; ++i) {
        lv_obj_t* chip = MakeCard(parent, 110, 42, ui_theme::kRadiusPill);
        lv_obj_set_pos(chip, 26 + i * 118, 411);
        EnableClick(chip, OnAiChip, const_cast<char*>(kChips[i]));
        lv_obj_t* cl = MakeText(chip, kChips[i], ui_theme::TextPrimary(), TextSize::kBody, true);
        lv_obj_center(cl);
    }

    g_ai_mic_btn = MakeRect(parent, 52, 52, ui_theme::AccentForest(), LV_RADIUS_CIRCLE);
    lv_obj_set_pos(g_ai_mic_btn, 396, 406);
    EnableClick(g_ai_mic_btn, OnAiMic, nullptr);
    g_ai_mic_icon = MakeIcon20(g_ai_mic_btn, MATERIAL_SYMBOLS_MIC_OFF, ui_theme::TextInverse());
    lv_obj_center(g_ai_mic_icon);

    std::vector<std::pair<std::string, std::string>> history;
    {
        std::lock_guard<std::mutex> lock(g_ai_chat_mutex);
        history = g_ai_chat_history;
        g_ai_chat_queue.clear();
        g_ai_seen_chat_revision = g_ai_chat_revision;
    }
    if (history.empty()) {
        AiAddBubble("assistant",
                    "你好，我是小智。点下方快捷指令，或直接说「你好小智」开始对话吧。");
    } else {
        for (const auto& item : history) {
            AiAddBubble(item.first.c_str(), item.second);
        }
    }
    lv_obj_scroll_to_y(g_ai_log, LV_COORD_MAX, LV_ANIM_OFF);
    AiUpdateStatus(QueryDeviceInfo());
}

/* ================= 计时器 ================= */
constexpr int kPresetCount = 4;
constexpr int kPresetSec[kPresetCount] = {60, 180, 300, 600};
constexpr const char* kPresetText[kPresetCount] = {"1 分钟", "3 分钟", "5 分钟", "10 分钟"};

/* 计时器四色圆环：4 色 × 5 段 = 20 段，从 12 点顺时针依次为 红 / 黄 / 绿 / 青。 */
constexpr int kTimerSegCount = 20;
constexpr int kTimerSegPerColor = 5;
constexpr uint32_t kTimerSegColors[4] = {0xFE0400, 0xF6D400, 0x0FFC53, 0x03E4FC};
constexpr float kTimerSegPi = 3.14159265358979f;
constexpr float kTimerRingPx = 376.0f;
constexpr float kTimerRingOuterR = 188.0f;
constexpr float kTimerRingThick = 24.0f; /* 段厚（16px 的 1.5 倍） */
constexpr float kTimerRingCorner = 3.0f; /* 断口拐角半径 */
constexpr float kTimerSegSpanDeg = 16.5f; /* 每段圆心角：缝隙约 4.7px */
lv_obj_t* g_timer_segs[kTimerSegCount] = {};        /* 亮色填充层 */
int g_timer_seg_state[kTimerSegCount] = {};         /* 0=熄灭 1=整段亮 2=部分剩余 */
int g_timer_seg_q[kTimerSegCount] = {};             /* 部分剩余量化值，避免重复栅格化 */

/* 每段圆角弧形预渲染为 A8 蒙版（完整段 + 运行中当前段的部分弧形），
 * 运行时只用 image_recolor 上色，设备端零变换绘制。 */
struct TimerSegMask {
    lv_image_dsc_t dsc{};
    uint8_t* data = nullptr;
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
};
TimerSegMask g_timer_masks[kTimerSegCount];
TimerSegMask g_timer_dyn_masks[kTimerSegCount];
bool g_timer_masks_ready = false;

uint8_t* AllocTimerMaskBuf(size_t n) {
#ifdef ESP_PLATFORM
    void* p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
    if (p == nullptr) {
        p = lv_malloc(n);
    }
    return static_cast<uint8_t*>(p);
#else
    return static_cast<uint8_t*>(lv_malloc(n));
#endif
}

void InitTimerMaskDsc(TimerSegMask& m, int x, int y, int w, int h, uint8_t* data) {
    m.x = x;
    m.y = y;
    m.w = w;
    m.h = h;
    m.data = data;
    m.dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    m.dsc.header.cf = LV_COLOR_FORMAT_A8;
    m.dsc.header.flags = 0;
    m.dsc.header.w = static_cast<uint32_t>(w);
    m.dsc.header.h = static_cast<uint32_t>(h);
    m.dsc.header.stride = static_cast<uint32_t>(w);
    m.dsc.data_size = static_cast<uint32_t>(w * h);
    m.dsc.data = data;
}

/* 将一段圆角弧形栅格化到 out（整环 376×376 局部坐标，区域 x0..x0+w-1, y0..y0+h-1）。
 * mid/half_span 为弧中点与半圆心角（弧度，自 12 点顺时针）。 */
void RasterTimerSegMask(uint8_t* out, int x0, int y0, int w, int h, float mid, float half_span) {
    constexpr float kCx = kTimerRingPx * 0.5f;
    constexpr float kCy = kTimerRingPx * 0.5f;
    constexpr float kR2 = kTimerRingOuterR;
    constexpr float kR1 = kR2 - kTimerRingThick;
    constexpr float kCorner = kTimerRingCorner;
    constexpr int kSS = 4; /* 4×4 超采样抗锯齿 */
    const float sin_mid = std::sin(mid);
    const float cos_mid = std::cos(mid);
    const float sin_h = std::sin(half_span);
    const float cos_h = std::cos(half_span);
    const float tan_h = sin_h / cos_h;
    for (int py = 0; py < h; ++py) {
        for (int px = 0; px < w; ++px) {
            int cov = 0;
            for (int sy = 0; sy < kSS; ++sy) {
                for (int sx = 0; sx < kSS; ++sx) {
                    const float fx = x0 + px + (sx + 0.5f) / kSS;
                    const float fy = y0 + py + (sy + 0.5f) / kSS;
                    const float dx = fx - kCx;
                    const float dy = fy - kCy;
                    /* 以弧中线为轴的局部坐标：s 向外径向分量，t 顺时针切向分量 */
                    const float s = dx * sin_mid - dy * cos_mid;
                    const float t = dx * cos_mid + dy * sin_mid;
                    if (s <= 0.0f) {
                        continue;
                    }
                    const float r2 = s * s + t * t;
                    if (r2 < kR1 * kR1 || r2 > kR2 * kR2) {
                        continue;
                    }
                    const float at = std::fabs(t);
                    if (at > s * tan_h) {
                        continue;
                    }
                    /* v：到径向断口直线的垂直距离；u：到内外圆弧的距离。
                     * 圆弧与径向直线正交，拐角即 [0,ρ]² 方块减去以 (ρ,ρ) 为圆心的四分之一圆。 */
                    const float v = s * sin_h - at * cos_h;
                    bool ok = v >= kCorner;
                    if (!ok) {
                        const float r = std::sqrt(r2);
                        const auto corner_ok = [v](float u) {
                            if (u >= kTimerRingCorner) {
                                return true;
                            }
                            const float du = u - kTimerRingCorner;
                            const float dv = v - kTimerRingCorner;
                            return du * du + dv * dv <= kTimerRingCorner * kTimerRingCorner;
                        };
                        ok = corner_ok(kR2 - r) && corner_ok(r - kR1);
                    }
                    if (ok) {
                        ++cov;
                    }
                }
            }
            out[py * w + px] = static_cast<uint8_t>(cov * 255 / (kSS * kSS));
        }
    }
}

void BuildTimerSegMasks() {
    if (g_timer_masks_ready) {
        return;
    }
    const float pitch = 2.0f * kTimerSegPi / kTimerSegCount;
    const float half = kTimerSegSpanDeg * 0.5f * kTimerSegPi / 180.0f;
    const float cx = kTimerRingPx * 0.5f;
    const float cy = kTimerRingPx * 0.5f;
    const float r1 = kTimerRingOuterR - kTimerRingThick;
    const float r2 = kTimerRingOuterR;
    for (int i = 0; i < kTimerSegCount; ++i) {
        const float mid = (i + 0.5f) * pitch;
        float minx = 1e9f, maxx = -1e9f, miny = 1e9f, maxy = -1e9f;
        for (int k = 0; k <= 32; ++k) {
            const float a = mid - half + (2.0f * half) * k / 32.0f;
            for (int ri = 0; ri < 2; ++ri) {
                const float r = ri == 0 ? r1 : r2;
                const float px = cx + r * std::sin(a);
                const float py = cy - r * std::cos(a);
                minx = std::min(minx, px);
                maxx = std::max(maxx, px);
                miny = std::min(miny, py);
                maxy = std::max(maxy, py);
            }
        }
        const int x0 = std::max(0, static_cast<int>(std::floor(minx)) - 1);
        const int y0 = std::max(0, static_cast<int>(std::floor(miny)) - 1);
        const int x1 = std::min(static_cast<int>(kTimerRingPx) - 1,
                                static_cast<int>(std::ceil(maxx)) + 1);
        const int y1 = std::min(static_cast<int>(kTimerRingPx) - 1,
                                static_cast<int>(std::ceil(maxy)) + 1);
        const int w = x1 - x0 + 1;
        const int h = y1 - y0 + 1;
        uint8_t* buf = AllocTimerMaskBuf(static_cast<size_t>(w) * h);
        uint8_t* dyn = AllocTimerMaskBuf(static_cast<size_t>(w) * h);
        if (buf == nullptr || dyn == nullptr) {
            continue;
        }
        RasterTimerSegMask(buf, x0, y0, w, h, mid, half);
        InitTimerMaskDsc(g_timer_masks[i], x0, y0, w, h, buf);
        InitTimerMaskDsc(g_timer_dyn_masks[i], x0, y0, w, h, dyn);
    }
    g_timer_masks_ready = true;
}

lv_obj_t* g_timer_digits = nullptr;
lv_obj_t* g_timer_state_pill = nullptr;
lv_obj_t* g_timer_state = nullptr;
lv_obj_t* g_timer_task = nullptr;
lv_obj_t* g_timer_toggle = nullptr;
lv_obj_t* g_timer_reset_label = nullptr;
lv_obj_t* g_timer_presets = nullptr;
lv_obj_t* g_preset_cards[kPresetCount] = {};
lv_obj_t* g_preset_labels[kPresetCount] = {};
int g_timer_last_sec = -1;
int g_timer_last_total = -1;
bool g_timer_last_running = false;
bool g_timer_last_reminding = false;
unsigned g_timer_seen_rev = 0xFFFFFFFFu;
/* 正面朝下取消计时后抑制重力自动开始，直到再次正面朝上或用户点开始按钮。 */
std::atomic<bool> g_gravity_suppress_start{false};

void TimerRender() {
    const TimerApp::Snapshot timer = TimerApp::GetInstance().Get();
    const unsigned rev = TimerApp::GetInstance().Revision();
    const int display_sec = (timer.finished || timer.reminding) ? 0 : timer.remaining_seconds;
    if (rev == g_timer_seen_rev && display_sec == g_timer_last_sec &&
        timer.total_seconds == g_timer_last_total && timer.running == g_timer_last_running &&
        timer.reminding == g_timer_last_reminding) {
        return;
    }
    g_timer_seen_rev = rev;
    g_timer_last_sec = display_sec;
    g_timer_last_total = timer.total_seconds;
    g_timer_last_running = timer.running;
    g_timer_last_reminding = timer.reminding;

    if (g_timer_task != nullptr && lv_obj_is_valid(g_timer_task)) {
        const std::string task =
            timer.active && !timer.task_name.empty() ? timer.task_name : std::string("倒计时");
        SetLabelIfChanged(g_timer_task, task.c_str());
    }
    SetLabelIfChanged(g_timer_digits, TimerApp::Format(display_sec).c_str());
    if (g_timer_digits != nullptr && lv_obj_is_valid(g_timer_digits)) {
        const bool alarm = timer.finished || timer.reminding;
        lv_obj_set_style_text_color(g_timer_digits,
                                    alarm ? ui_theme::Danger() : ui_theme::TextPrimary(), 0);
    }

    if (g_timer_state != nullptr && lv_obj_is_valid(g_timer_state)) {
        std::string state = "准备就绪";
        lv_color_t text_col = ui_theme::TextSecondary();
        lv_color_t pill_bg = ui_theme::BgCardInset();
        lv_color_t pill_border = ui_theme::BorderCard();
        if (timer.reminding) {
            state = "时间到 · 已提醒 " + std::to_string(timer.reminder_count) + " 次";
            text_col = ui_theme::Danger();
            pill_bg = ui_theme::AccentApricotSoft();
            pill_border = ui_theme::Danger();
        } else if (timer.finished || timer.remaining_seconds <= 0) {
            state = "时间到";
            text_col = ui_theme::Danger();
            pill_bg = ui_theme::AccentApricotSoft();
            pill_border = ui_theme::Danger();
        } else if (timer.running) {
            state = "倒计时中";
            text_col = ui_theme::AccentForest();
            pill_bg = ui_theme::AccentForestSoft();
            pill_border = ui_theme::AccentForestBorder();
        } else if (timer.active && timer.remaining_seconds != timer.total_seconds) {
            state = "已暂停";
            text_col = ui_theme::AccentApricot();
            pill_bg = ui_theme::AccentApricotSoft();
            pill_border = ui_theme::AccentApricotBorder();
        }
        SetLabelIfChanged(g_timer_state, state.c_str());
        lv_obj_set_style_text_color(g_timer_state, text_col, 0);
        if (g_timer_state_pill != nullptr && lv_obj_is_valid(g_timer_state_pill)) {
            lv_obj_set_style_bg_color(g_timer_state_pill, pill_bg, 0);
            lv_obj_set_style_border_color(g_timer_state_pill, pill_border, 0);
        }
    }
    /* 20 段圆环：按剩余比例连续收缩。剩余弧从 12 点顺时针铺开，
     * 末尾段按剩余角度局部重栅格化为部分弧实现逐秒缩短；
     * 已走完的段隐藏亮层，完全透明直接露出背景。 */
    constexpr float kPitchDeg = 360.0f / static_cast<float>(kTimerSegCount);
    constexpr float kHalfGapDeg = (kPitchDeg - kTimerSegSpanDeg) * 0.5f;
    const float remain_deg =
        (timer.total_seconds > 0 && display_sec > 0)
            ? 360.0f * static_cast<float>(display_sec) / static_cast<float>(timer.total_seconds)
            : 0.0f;
    for (int i = 0; i < kTimerSegCount; ++i) {
        lv_obj_t* seg = g_timer_segs[i];
        if (seg == nullptr || !lv_obj_is_valid(seg)) {
            continue;
        }
        const float seg_start = i * kPitchDeg + kHalfGapDeg;
        const float seg_end = (i + 1) * kPitchDeg - kHalfGapDeg;
        int state = 0;
        int q = 0;
        if (remain_deg >= seg_end) {
            state = 1;
        } else if (remain_deg > seg_start) {
            q = static_cast<int>((remain_deg - seg_start) * 100.0f + 0.5f); /* 0.01° 量化 */
            if (q > 0) {
                state = 2;
            }
        }
        if (state == g_timer_seg_state[i] && (state != 2 || q == g_timer_seg_q[i])) {
            continue;
        }
        if (state == 0) {
            g_timer_seg_state[i] = 0;
            g_timer_seg_q[i] = 0;
            lv_obj_add_flag(seg, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        if (state == 1) {
            g_timer_seg_state[i] = 1;
            g_timer_seg_q[i] = 0;
            lv_image_set_src(seg, &g_timer_masks[i].dsc);
            lv_obj_remove_flag(seg, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        /* state == 2：当前段只保留前 q*0.01° 的弧，栅格化到动态蒙版 */
        TimerSegMask& dyn = g_timer_dyn_masks[i];
        if (dyn.data == nullptr) {
            /* 动态蒙版不可用时退化为整段亮 */
            if (g_timer_seg_state[i] != 1) {
                g_timer_seg_state[i] = 1;
                g_timer_seg_q[i] = 0;
                lv_image_set_src(seg, &g_timer_masks[i].dsc);
                lv_obj_remove_flag(seg, LV_OBJ_FLAG_HIDDEN);
            }
            continue;
        }
        const bool was_partial = g_timer_seg_state[i] == 2;
        g_timer_seg_state[i] = 2;
        g_timer_seg_q[i] = q;
        const float deg2rad = kTimerSegPi / 180.0f;
        const float a = seg_start * deg2rad;
        const float b = (seg_start + q * 0.01f) * deg2rad;
        RasterTimerSegMask(dyn.data, dyn.x, dyn.y, dyn.w, dyn.h, (a + b) * 0.5f, (b - a) * 0.5f);
        if (was_partial) {
            /* A8 变量图直接引用 RAM 缓冲，就地重绘即可生效 */
            lv_obj_invalidate(seg);
        } else {
            lv_image_set_src(seg, &dyn.dsc);
            lv_obj_remove_flag(seg, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (g_timer_toggle != nullptr && lv_obj_is_valid(g_timer_toggle)) {
        const char* label = "开始";
        if (timer.reminding) {
            label = "重新开始";
        } else if (timer.running) {
            label = "暂停";
        } else if (timer.active && timer.remaining_seconds > 0 &&
                   timer.remaining_seconds != timer.total_seconds) {
            label = "继续";
        }
        SetLabelIfChanged(g_timer_toggle, label);
    }
    SetLabelIfChanged(g_timer_reset_label, timer.reminding ? "停止提醒" : "重置");

    /* 运行态收起预设胶囊，让圆环完整露出；待机/暂停态恢复 */
    auto set_hidden = [](lv_obj_t* o, bool hidden) {
        if (o == nullptr || !lv_obj_is_valid(o)) {
            return;
        }
        if (hidden) {
            lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
        }
    };
    set_hidden(g_timer_presets, timer.running);
    /* 运行态仅隐藏预设胶囊，不重排任务名/大数字/状态胶囊，保持与待机态相同的垂直位置。 */

    for (int i = 0; i < kPresetCount; ++i) {
        lv_obj_t* card = g_preset_cards[i];
        if (card == nullptr || !lv_obj_is_valid(card)) {
            continue;
        }
        const bool on = (timer.total_seconds == kPresetSec[i]);
        lv_obj_set_style_bg_color(card, on ? ui_theme::AccentForestSoft() : ui_theme::BgCard(), 0);
        lv_obj_set_style_border_color(card, on ? ui_theme::AccentForest() : ui_theme::BorderCard(),
                                      0);
        if (g_preset_labels[i] != nullptr && lv_obj_is_valid(g_preset_labels[i])) {
            lv_obj_set_style_text_color(
                g_preset_labels[i], on ? ui_theme::AccentForest() : ui_theme::TextSecondary(), 0);
        }
    }
}

void OnTimerStartPause(lv_event_t*) {
    TimerApp& timer = TimerApp::GetInstance();
    const TimerApp::Snapshot snapshot = timer.Get();
    /* 用户手动点开始：解除正面朝下取消后的重力开始抑制 */
    g_gravity_suppress_start.store(false, std::memory_order_release);
    if (snapshot.reminding) {
        timer.Start(snapshot.total_seconds, snapshot.task_name);
        /* 本端已重新开始：丢弃挂起的到点语音提醒并断开云端对话 */
        Application::GetInstance().EndVoiceSession();
    } else if (snapshot.running) {
        timer.Pause();
    } else if (snapshot.active && snapshot.remaining_seconds > 0) {
        timer.Resume();
    } else {
        timer.Start(snapshot.total_seconds);
    }
    g_timer_seen_rev = 0xFFFFFFFFu;
    TimerRender();
}

void OnTimerReset(lv_event_t*) {
    TimerApp& timer = TimerApp::GetInstance();
    if (timer.Get().reminding) {
        timer.AcknowledgeReminder();
        music::MusicApp::Get().EndDuck();
        /* 本端已关闭计时器：丢弃挂起的到点语音提醒并断开云端对话，小智不再回应 */
        Application::GetInstance().EndVoiceSession();
    } else {
        timer.Stop();
    }
    g_timer_seen_rev = 0xFFFFFFFFu;
    TimerRender();
}

void OnTimerPreset(lv_event_t* e) {
    const int sec = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    TimerApp& timer = TimerApp::GetInstance();
    timer.Stop();
    timer.SetDuration(sec);
    g_timer_seen_rev = 0xFFFFFFFFu;
    TimerRender();
}

void TimerStep(int delta) {
    TimerApp& timer = TimerApp::GetInstance();
    const int total = std::clamp(timer.Get().total_seconds + delta, 60, 3600);
    timer.Stop();
    timer.SetDuration(total);
    g_timer_seen_rev = 0xFFFFFFFFu;
    TimerRender();
}

/* 计时器页手势：上滑 +1 分钟、下滑 -1 分钟（替代原 -1分/+1分 按钮）；
 * 左右滑动不处理，继续交给 UiManager 的全局手势（右滑返回）。 */
void OnTimerGesture(lv_event_t*) {
    const lv_indev_t* indev = lv_indev_get_act();
    if (indev == nullptr) {
        return;
    }
    const lv_dir_t dir = lv_indev_get_gesture_dir(indev);
    if (dir != LV_DIR_TOP && dir != LV_DIR_BOTTOM) {
        return;
    }
    TimerApp& timer = TimerApp::GetInstance();
    if (timer.Get().running) {
        /* 倒计时运行中不通过手势改时长，避免误触中断计时 */
        return;
    }
    TimerStep(dir == LV_DIR_TOP ? 60 : -60);
    ESP_LOGI(kTag, "Timer gesture: swipe %s -> %d min", dir == LV_DIR_TOP ? "up" : "down",
             TimerApp::GetInstance().Get().total_seconds / 60);
}

void CreateTimerPage(lv_obj_t* parent) {
    AddBackground(parent);

    /* 手势注册在页面容器上：上下滑动调节 ±1 分钟，左右滑动仍由全局手势处理 */
    lv_obj_add_event_cb(parent, OnTimerGesture, LV_EVENT_GESTURE, nullptr);

    /* 四色分段倒计时圆环：376×376 居中，4 色 × 5 段 = 20 段，顶部到标题上沿 y=52。
     * 每段为沿圆周弧度的圆角弧形（段厚 24px、拐角半径 3px、缝隙约 4.7px），以 A8 蒙版贴图绘制。 */
    constexpr int kRingSize = 376;
    constexpr int kRingPad = (ui_theme::kScreenW - kRingSize) / 2;

    lv_obj_t* ring = lv_obj_create(parent);
    Reset(ring);
    lv_obj_set_size(ring, kRingSize, kRingSize);
    lv_obj_set_pos(ring, kRingPad, kRingPad);

    BuildTimerSegMasks();
    for (int i = 0; i < kTimerSegCount; ++i) {
        const TimerSegMask& m = g_timer_masks[i];
        if (m.data == nullptr) {
            continue;
        }
        const lv_color_t color = lv_color_hex(kTimerSegColors[i / kTimerSegPerColor]);

        /* 亮色填充层：整段亮，或由动态蒙版裁出的剩余部分弧；走完的段隐藏后完全透出背景 */
        lv_obj_t* seg = lv_image_create(ring);
        lv_image_set_src(seg, &m.dsc);
        lv_obj_set_pos(seg, m.x, m.y);
        lv_obj_set_style_image_recolor(seg, color, 0);
        lv_obj_set_style_image_recolor_opa(seg, LV_OPA_COVER, 0);
        lv_obj_set_style_image_opa(seg, LV_OPA_COVER, 0);
        lv_obj_remove_flag(seg, LV_OBJ_FLAG_CLICKABLE);
        g_timer_segs[i] = seg;
        g_timer_seg_state[i] = 1;
        g_timer_seg_q[i] = 0;
    }

    CreateStatusBar(parent);
    CreateHeader(parent, nullptr);

    /* 环内信息：任务名 / 大数字 / 状态胶囊 */
    g_timer_task = MakeText(ring, "倒计时", ui_theme::TextSecondary(), TextSize::kSmall, true);
    lv_obj_set_width(g_timer_task, 200);
    lv_obj_set_style_text_align(g_timer_task, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(g_timer_task, LV_LABEL_LONG_DOT);
    lv_obj_align(g_timer_task, LV_ALIGN_CENTER, 0, -122);

    /* 缩放锚点取中心 (50,50)：真机按 Montserrat 48 缩放绘制，左锚点会让文字整体右偏 */
    g_timer_digits = MakeDigits(ring, "05:00", ui_theme::TextPrimary(), 72, 50, 50);
    lv_obj_align(g_timer_digits, LV_ALIGN_CENTER, 0, -64);

    g_timer_state_pill =
        MakeRect(ring, LV_SIZE_CONTENT, 24, ui_theme::BgCardInset(), ui_theme::kRadiusPill);
    lv_obj_set_style_border_width(g_timer_state_pill, ui_theme::kBorderW, 0);
    lv_obj_set_style_border_color(g_timer_state_pill, ui_theme::BorderCard(), 0);
    lv_obj_set_style_border_opa(g_timer_state_pill, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_hor(g_timer_state_pill, 12, 0);
    lv_obj_set_style_pad_ver(g_timer_state_pill, 2, 0);
    lv_obj_align(g_timer_state_pill, LV_ALIGN_CENTER, 0, -10);

    g_timer_state =
        MakeText(g_timer_state_pill, "准备就绪", ui_theme::TextSecondary(), TextSize::kSmall, true);
    lv_obj_set_style_max_width(g_timer_state, 170, 0);
    lv_label_set_long_mode(g_timer_state, LV_LABEL_LONG_DOT);
    CenterTextOptically(g_timer_state);

    /* 预设时长：环内底部一排 4 个胶囊（待机/暂停态显示，运行态自动收起） */
    g_timer_presets = lv_obj_create(ring);
    Reset(g_timer_presets);
    lv_obj_set_size(g_timer_presets, 300, 36);
    lv_obj_align(g_timer_presets, LV_ALIGN_CENTER, 0, 38);
    for (int i = 0; i < kPresetCount; ++i) {
        lv_obj_t* card = MakeRect(g_timer_presets, 70, 32, ui_theme::BgCard(), ui_theme::kRadiusPill);
        lv_obj_set_style_border_width(card, ui_theme::kBorderW, 0);
        lv_obj_set_style_border_color(card, ui_theme::BorderCard(), 0);
        lv_obj_set_style_border_opa(card, LV_OPA_COVER, 0);
        lv_obj_set_pos(card, 2 + i * 75, 2);
        EnableClick(card, OnTimerPreset,
                    reinterpret_cast<void*>(static_cast<intptr_t>(kPresetSec[i])));
        g_preset_cards[i] = card;
        g_preset_labels[i] =
            MakeText(card, kPresetText[i], ui_theme::TextSecondary(), TextSize::kSmall, true);
        lv_obj_center(g_preset_labels[i]);
    }

    /* 环内底部主/次操作按钮：开始 + 重置，两者同尺寸 108×42、居中对称、间距 8px */
    lv_obj_t* start = MakePrimaryButton(ring, 108, 42, "开始", OnTimerStartPause, nullptr,
                                        ui_theme::kRadiusPill);
    lv_obj_align(start, LV_ALIGN_CENTER, -58, 90);
    g_timer_toggle = lv_obj_get_child(start, 0);

    lv_obj_t* reset =
        MakeGhostButton(ring, 108, 42, "重置", OnTimerReset, nullptr, ui_theme::kRadiusPill);
    lv_obj_align(reset, LV_ALIGN_CENTER, 58, 90);
    g_timer_reset_label = lv_obj_get_child(reset, 0);

    g_timer_seen_rev = 0xFFFFFFFFu;
    TimerRender();
}

/* ================= 闹钟 ================= */
constexpr int kAlarmRowHeight = 66;
constexpr int kAlarmRowGap = 8;

lv_obj_t* g_alarm_list = nullptr;
lv_obj_t* g_alarm_empty = nullptr;
lv_obj_t* g_alarm_editor = nullptr;
lv_obj_t* g_alarm_edit_hour_lbl = nullptr;
lv_obj_t* g_alarm_edit_min_lbl = nullptr;
lv_obj_t* g_alarm_edit_label_lbl = nullptr;
lv_obj_t* g_alarm_edit_title = nullptr;
lv_obj_t* g_alarm_repeat_btns[3] = {};
lv_obj_t* g_alarm_repeat_labels[3] = {};
constexpr std::uint8_t kRepeatMasks[3] = {0x00, 0x3E, 0x80};
constexpr const char* kRepeatNames[3] = {"每天", "工作日", "单次"};
constexpr int kAlarmLabelPresetCount = 6;
constexpr const char* kAlarmLabelPresets[kAlarmLabelPresetCount] = {"新闹钟", "起床", "喝水",
                                                                    "提醒",   "运动", "睡觉"};

std::uint64_t g_alarm_edit_id = 0;
int g_alarm_edit_hour = 7;
int g_alarm_edit_minute = 0;
std::uint8_t g_alarm_edit_mask = 0;
std::string g_alarm_edit_label = "新闹钟";
int g_alarm_label_idx = 0;
unsigned g_alarm_revision = 0xFFFFFFFFu;

void AlarmEditorRender() {
    char hbuf[8];
    char mbuf[8];
    std::snprintf(hbuf, sizeof(hbuf), "%02d", g_alarm_edit_hour);
    std::snprintf(mbuf, sizeof(mbuf), "%02d", g_alarm_edit_minute);
    SetLabelIfChanged(g_alarm_edit_hour_lbl, hbuf);
    SetLabelIfChanged(g_alarm_edit_min_lbl, mbuf);
    SetLabelIfChanged(g_alarm_edit_label_lbl,
                      g_alarm_edit_label.empty() ? "新闹钟" : g_alarm_edit_label.c_str());
    SetLabelIfChanged(g_alarm_edit_title, g_alarm_edit_id != 0 ? "编辑闹钟" : "添加闹钟");
    for (int i = 0; i < 3; ++i) {
        if (g_alarm_repeat_btns[i] == nullptr || !lv_obj_is_valid(g_alarm_repeat_btns[i])) {
            continue;
        }
        const bool active = (i == 0 && (g_alarm_edit_mask == 0 || g_alarm_edit_mask == 0x7F)) ||
                            (i > 0 && g_alarm_edit_mask == kRepeatMasks[i]);
        lv_obj_set_style_bg_color(g_alarm_repeat_btns[i],
                                  active ? ui_theme::AccentSoft() : ui_theme::BgBottom(), 0);
        lv_obj_set_style_border_color(g_alarm_repeat_btns[i],
                                      active ? ui_theme::Accent() : ui_theme::BorderCard(), 0);
        if (g_alarm_repeat_labels[i] != nullptr && lv_obj_is_valid(g_alarm_repeat_labels[i])) {
            lv_obj_set_style_text_color(g_alarm_repeat_labels[i],
                                        active ? ui_theme::Accent() : ui_theme::TextSecondary(), 0);
        }
    }
}

void AlarmEditorHide() {
    if (g_alarm_editor != nullptr && lv_obj_is_valid(g_alarm_editor)) {
        lv_obj_add_flag(g_alarm_editor, LV_OBJ_FLAG_HIDDEN);
    }
    g_alarm_edit_id = 0;
}

void AlarmEditorShow(std::uint64_t id) {
    const auto alarms = AlarmApp::GetInstance().List();
    const AlarmApp::Alarm* target = nullptr;
    for (const auto& alarm : alarms) {
        if (alarm.id == id && id != 0) {
            target = &alarm;
            break;
        }
    }
    if (target != nullptr) {
        g_alarm_edit_hour = target->hour;
        g_alarm_edit_minute = target->minute;
        g_alarm_edit_mask = target->weekday_mask;
        g_alarm_edit_label = target->label.empty() ? "新闹钟" : target->label;
        g_alarm_edit_id = target->id;
    } else {
        g_alarm_edit_hour = 7;
        g_alarm_edit_minute = 0;
        g_alarm_edit_mask = 0;
        g_alarm_edit_label = "新闹钟";
        g_alarm_label_idx = 0;
        g_alarm_edit_id = 0;
    }
    AlarmEditorRender();
    if (g_alarm_editor != nullptr && lv_obj_is_valid(g_alarm_editor)) {
        lv_obj_remove_flag(g_alarm_editor, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(g_alarm_editor);
    }
}

void OnAlarmHourStep(lv_event_t* e) {
    const int d = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    g_alarm_edit_hour = (g_alarm_edit_hour + d + 24) % 24;
    AlarmEditorRender();
}

void OnAlarmMinuteStep(lv_event_t* e) {
    const int d = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    g_alarm_edit_minute = (g_alarm_edit_minute + d + 60) % 60;
    AlarmEditorRender();
}

void OnAlarmLabelCycle(lv_event_t*) {
    g_alarm_label_idx = (g_alarm_label_idx + 1) % kAlarmLabelPresetCount;
    g_alarm_edit_label = kAlarmLabelPresets[g_alarm_label_idx];
    AlarmEditorRender();
}

void OnAlarmRepeatSelect(lv_event_t* e) {
    const int idx = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    if (idx >= 0 && idx < 3) {
        g_alarm_edit_mask = kRepeatMasks[idx];
        AlarmEditorRender();
    }
}

void OnAlarmEditorCancel(lv_event_t*) { AlarmEditorHide(); }

void OnAlarmEditorSave(lv_event_t*) {
    AlarmApp& app = AlarmApp::GetInstance();
    const std::string lbl = g_alarm_edit_label.empty() ? "闹钟" : g_alarm_edit_label;
    if (g_alarm_edit_id != 0) {
        app.UpdateById(g_alarm_edit_id, g_alarm_edit_hour, g_alarm_edit_minute, lbl,
                       g_alarm_edit_mask);
    } else {
        app.Add(g_alarm_edit_hour, g_alarm_edit_minute, lbl, g_alarm_edit_mask);
    }
    AlarmEditorHide();
    AlarmRender();
}

void OnAlarmToggle(lv_event_t* e) {
    const auto id =
        static_cast<std::uint64_t>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(e)));
    AlarmApp& app = AlarmApp::GetInstance();
    for (const auto& alarm : app.List()) {
        if (alarm.id == id) {
            app.SetEnabledById(id, !alarm.enabled);
            AlarmRender();
            return;
        }
    }
}

void OnAlarmDelete(lv_event_t* e) {
    const auto id =
        static_cast<std::uint64_t>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(e)));
    AlarmApp::GetInstance().RemoveById(id);
    AlarmRender();
}

void OnAlarmEdit(lv_event_t* e) {
    const auto id =
        static_cast<std::uint64_t>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(e)));
    AlarmEditorShow(id);
}

void OnAlarmAdd(lv_event_t*) { AlarmEditorShow(0); }

void AlarmRender() {
    AlarmApp& app = AlarmApp::GetInstance();
    g_alarm_revision = app.Revision();
    if (g_alarm_list == nullptr || !lv_obj_is_valid(g_alarm_list)) {
        return;
    }
    lv_obj_clean(g_alarm_list);
    const auto alarms = app.List();

    if (g_alarm_empty != nullptr && lv_obj_is_valid(g_alarm_empty)) {
        if (alarms.empty()) {
            lv_obj_remove_flag(g_alarm_empty, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(g_alarm_empty, LV_OBJ_FLAG_HIDDEN);
        }
    }

    static const lv_point_precise_t kAlarmVDivPts[2] = {{0, 0}, {0, 36}};
    constexpr int kRowW = ui_theme::kScreenW - ui_theme::kPagePadX * 2;

    for (size_t i = 0; i < alarms.size(); ++i) {
        const auto& alarm = alarms[i];
        lv_obj_t* card = MakeCard(g_alarm_list, kRowW, kAlarmRowHeight, ui_theme::kRadiusCard);
        lv_obj_set_pos(card, 0, static_cast<int>(i) * (kAlarmRowHeight + kAlarmRowGap));
        EnableClick(card, OnAlarmEdit, reinterpret_cast<void*>(static_cast<uintptr_t>(alarm.id)));
        if (!alarm.enabled) {
            lv_obj_set_style_bg_color(card, ui_theme::BgCardInset(), 0);
        }

        char tbuf[12];
        std::snprintf(tbuf, sizeof(tbuf), "%02d:%02d", alarm.hour, alarm.minute);
        lv_obj_t* time_label = MakeDigits(
            card, tbuf, alarm.enabled ? ui_theme::TextPrimary() : ui_theme::TextMuted(), 28);
        lv_obj_align(time_label, LV_ALIGN_LEFT_MID, 14, 0);

        lv_obj_t* vdash = lv_line_create(card);
        Reset(vdash);
        lv_line_set_points(vdash, kAlarmVDivPts, 2);
        lv_obj_align(vdash, LV_ALIGN_LEFT_MID, 108, 0);
        lv_obj_set_style_line_width(vdash, 1, 0);
        lv_obj_set_style_line_color(vdash, ui_theme::BorderDashed(), 0);
        lv_obj_set_style_line_opa(vdash, LV_OPA_COVER, 0);
        lv_obj_set_style_line_dash_width(vdash, ui_theme::kTicketDashW, 0);
        lv_obj_set_style_line_dash_gap(vdash, ui_theme::kTicketDashGap, 0);

        const std::string title_txt = alarm.label.empty() ? std::string("闹钟") : alarm.label;
        lv_obj_t* title = MakeText(card, title_txt.c_str(),
                                   alarm.enabled ? ui_theme::TextPrimary() : ui_theme::TextMuted(),
                                   TextSize::kBody, false);
        lv_obj_set_width(title, 200);
        lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
        lv_obj_align(title, LV_ALIGN_TOP_LEFT, 120, 12);

        const std::string rep_txt = AlarmApp::RepeatText(alarm.weekday_mask);
        lv_obj_t* rep = MakeText(card, rep_txt.c_str(),
                                 alarm.enabled ? ui_theme::TextSecondary() : ui_theme::TextMuted(),
                                 TextSize::kSmall, false);
        lv_obj_set_width(rep, 200);
        lv_label_set_long_mode(rep, LV_LABEL_LONG_DOT);
        lv_obj_align(rep, LV_ALIGN_BOTTOM_LEFT, 120, -11);

        lv_obj_t* sw = MakeSwitch(card, alarm.enabled, nullptr);
        lv_obj_add_event_cb(sw, OnAlarmToggle, LV_EVENT_CLICKED,
                            reinterpret_cast<void*>(static_cast<uintptr_t>(alarm.id)));
        lv_obj_align(sw, LV_ALIGN_RIGHT_MID, -56, 0);
        lv_obj_clear_flag(sw, LV_OBJ_FLAG_EVENT_BUBBLE);

        lv_obj_t* del = MakeRect(card, 34, 34, ui_theme::BgCardInset(), 10);
        lv_obj_align(del, LV_ALIGN_RIGHT_MID, -12, 0);
        EnableClick(del, OnAlarmDelete, reinterpret_cast<void*>(static_cast<uintptr_t>(alarm.id)));
        lv_obj_clear_flag(del, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_t* del_ic = MakeIcon20(del, MATERIAL_SYMBOLS_DELETE, ui_theme::TextSecondary());
        lv_obj_center(del_ic);
    }
}

void CreateAlarmPage(lv_obj_t* parent) {
    AddBackground(parent);
    CreateStatusBar(parent);
    CreateHeader(parent, "闹钟");

    constexpr int kCardW = ui_theme::kScreenW - ui_theme::kPagePadX * 2;

    /* 直接展示闹钟列表（去掉顶部多余的模拟时钟摘要卡） */
    g_alarm_list = lv_obj_create(parent);
    Reset(g_alarm_list);
    lv_obj_set_pos(g_alarm_list, ui_theme::kPagePadX, 92);
    lv_obj_set_size(g_alarm_list, kCardW, 302);
    lv_obj_add_flag(g_alarm_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(g_alarm_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(g_alarm_list, LV_SCROLLBAR_MODE_OFF);

    g_alarm_empty = MakeCard(parent, kCardW, 96, ui_theme::kRadiusCard);
    lv_obj_set_pos(g_alarm_empty, ui_theme::kPagePadX, 136);
    lv_obj_t* empty_lbl = MakeText(g_alarm_empty, "还没有闹钟，点击下方按钮添加",
                                   ui_theme::TextSecondary(), TextSize::kSmall, true);
    lv_obj_center(empty_lbl);

    /* 底部主按钮：左右内缩 36px 避开底部物理圆角 */
    lv_obj_t* add = MakePrimaryButton(parent, 408, 44, "+ 添加闹钟", OnAlarmAdd, nullptr,
                                      ui_theme::kRadiusInset);
    lv_obj_set_pos(add, 36, 408);

    /* 严格对齐原型 HTML 的添加/编辑闹钟弹层 */
    g_alarm_editor = MakeRect(parent, 480, 480, ui_theme::ModalScrim(), 0, 115);
    lv_obj_set_pos(g_alarm_editor, 0, 0);
    EnableClick(g_alarm_editor, OnAlarmEditorCancel, nullptr);

    lv_obj_t* card = MakeCard(g_alarm_editor, 404, 282, ui_theme::kRadiusHero);
    lv_obj_center(card);
    EnableClick(card, nullptr);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_EVENT_BUBBLE);

    g_alarm_edit_title =
        MakeText(card, "添加闹钟", ui_theme::TextPrimary(), TextSize::kTitle, false);
    lv_obj_set_pos(g_alarm_edit_title, 20, 16);

    /* 行 1：时间  [ - ] 07 [ + ] : [ - ] 00 [ + ] */
    lv_obj_t* time_lbl = MakeText(card, "时间", ui_theme::TextSecondary(), TextSize::kSmall, false);
    lv_obj_set_pos(time_lbl, 20, 72);

    auto make_small_step = [card](const char* text, lv_event_cb_t cb, int delta) {
        lv_obj_t* b = MakeRect(card, 38, 36, ui_theme::BgBottom(), 10);
        lv_obj_set_style_border_width(b, ui_theme::kBorderW, 0);
        lv_obj_set_style_border_color(b, ui_theme::BorderCard(), 0);
        lv_obj_set_style_border_opa(b, LV_OPA_COVER, 0);
        EnableClick(b, cb, reinterpret_cast<void*>(static_cast<intptr_t>(delta)));
        lv_obj_t* l = MakeText(b, text, ui_theme::TextPrimary(), TextSize::kBody, true);
        lv_obj_center(l);
        return b;
    };
    lv_obj_t* h_dn = make_small_step("-", OnAlarmHourStep, -1);
    lv_obj_set_pos(h_dn, 94, 62);
    g_alarm_edit_hour_lbl = MakeText(card, "07", ui_theme::TextPrimary(), TextSize::kBody, true);
    lv_obj_set_width(g_alarm_edit_hour_lbl, 56);
    lv_obj_set_style_text_align(g_alarm_edit_hour_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(g_alarm_edit_hour_lbl, 134, 70);
    lv_obj_t* h_up = make_small_step("+", OnAlarmHourStep, 1);
    lv_obj_set_pos(h_up, 192, 62);

    lv_obj_t* colon = MakeText(card, ":", ui_theme::TextSecondary(), TextSize::kBody, true);
    lv_obj_set_width(colon, 16);
    lv_obj_set_style_text_align(colon, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(colon, 232, 70);

    lv_obj_t* m_dn = make_small_step("-", OnAlarmMinuteStep, -1);
    lv_obj_set_pos(m_dn, 250, 62);
    g_alarm_edit_min_lbl = MakeText(card, "00", ui_theme::TextPrimary(), TextSize::kBody, true);
    lv_obj_set_width(g_alarm_edit_min_lbl, 56);
    lv_obj_set_style_text_align(g_alarm_edit_min_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(g_alarm_edit_min_lbl, 290, 70);
    lv_obj_t* m_up = make_small_step("+", OnAlarmMinuteStep, 1);
    lv_obj_set_pos(m_up, 348, 62);

    /* 行 2：标签（点击循环切换常用闹钟标签） */
    lv_obj_t* tag_lbl = MakeText(card, "标签", ui_theme::TextSecondary(), TextSize::kSmall, false);
    lv_obj_set_pos(tag_lbl, 20, 122);
    lv_obj_t* tag_box = MakeRect(card, 292, 38, ui_theme::BgBottom(), 10);
    lv_obj_set_style_border_width(tag_box, ui_theme::kBorderW, 0);
    lv_obj_set_style_border_color(tag_box, ui_theme::BorderCard(), 0);
    lv_obj_set_style_border_opa(tag_box, LV_OPA_COVER, 0);
    lv_obj_set_pos(tag_box, 94, 112);
    EnableClick(tag_box, OnAlarmLabelCycle, nullptr);
    g_alarm_edit_label_lbl =
        MakeText(tag_box, "新闹钟", ui_theme::TextPrimary(), TextSize::kSmall, false);
    lv_obj_align(g_alarm_edit_label_lbl, LV_ALIGN_LEFT_MID, 12, 0);
    lv_obj_t* tag_hint =
        MakeText(tag_box, "点击切换", ui_theme::TextMuted(), TextSize::kSmall, false);
    lv_obj_align(tag_hint, LV_ALIGN_RIGHT_MID, -10, 0);

    /* 行 3：重复（每天 / 工作日 / 单次） */
    lv_obj_t* rep_lbl = MakeText(card, "重复", ui_theme::TextSecondary(), TextSize::kSmall, false);
    lv_obj_set_pos(rep_lbl, 20, 174);
    for (int i = 0; i < 3; ++i) {
        lv_obj_t* rb = MakeCard(card, 92, 36, 10);
        lv_obj_set_pos(rb, 94 + i * 100, 164);
        EnableClick(rb, OnAlarmRepeatSelect, reinterpret_cast<void*>(static_cast<intptr_t>(i)));
        g_alarm_repeat_btns[i] = rb;
        g_alarm_repeat_labels[i] =
            MakeText(rb, kRepeatNames[i], ui_theme::TextSecondary(), TextSize::kSmall, true);
        lv_obj_center(g_alarm_repeat_labels[i]);
    }

    /* 右下角：取消 + 保存 */
    lv_obj_t* cancel = MakeGhostButton(card, 78, 40, "取消", OnAlarmEditorCancel, nullptr,
                                       ui_theme::kRadiusControl);
    lv_obj_set_pos(cancel, 222, 222);
    lv_obj_t* save = MakePrimaryButton(card, 78, 40, "保存", OnAlarmEditorSave, nullptr,
                                       ui_theme::kRadiusControl);
    lv_obj_set_pos(save, 308, 222);

    lv_obj_add_flag(g_alarm_editor, LV_OBJ_FLAG_HIDDEN);
    AlarmRender();
}

/* ================= 天气 ================= */
constexpr int kWeatherHours = 6; /* 6 列宽敞排版，不出现空的第 8 列 */
constexpr int kWeatherDays = 4;
constexpr int kWeatherBarW = 168;

lv_obj_t* g_weather_temp = nullptr;
lv_obj_t* g_weather_desc = nullptr;
lv_obj_t* g_weather_place = nullptr;
lv_obj_t* g_weather_icon = nullptr;
lv_obj_t* g_weather_metrics = nullptr;
lv_obj_t* g_weather_updated = nullptr;
lv_obj_t* g_weather_mode_pill = nullptr;
lv_obj_t* g_weather_mode = nullptr;
lv_obj_t* g_weather_hour_label[kWeatherHours] = {};
lv_obj_t* g_weather_hour_icon[kWeatherHours] = {};
lv_obj_t* g_weather_hour_temp[kWeatherHours] = {};
lv_obj_t* g_weather_day_label[kWeatherDays] = {};
lv_obj_t* g_weather_day_icon[kWeatherDays] = {};
lv_obj_t* g_weather_day_bar[kWeatherDays] = {};
lv_obj_t* g_weather_day_range[kWeatherDays] = {};
lv_obj_t* g_weather_sheet = nullptr;
unsigned g_weather_revision = 0xFFFFFFFFu;
int g_weather_return_seconds = -1;

void WeatherRender() {
    WeatherApp& weather = WeatherApp::GetInstance();
    g_weather_revision = weather.Revision();
    const WeatherApp::Snapshot snapshot = weather.GetSnapshot();
    const WeatherApp::Data& data = snapshot.data;
    const WeatherApp::Status status = snapshot.status;

    char temp_text[16] = "--°";
    std::string desc_text = "暂未获取";
    std::string place_text = weather.City();
    std::string metrics_text;
    std::string updated_text;
    int icon_code = 1;
    bool has_error = false;

    if (status == WeatherApp::Status::kError) {
        place_text = "获取失败：" + snapshot.error;
        desc_text = "点右上角重试";
        has_error = true;
    } else if (status == WeatherApp::Status::kLoading) {
        place_text = weather.City() + " · 正在更新…";
        if (data.valid) {
            std::snprintf(temp_text, sizeof(temp_text), "%.0f°", data.temp_c);
            desc_text = data.desc;
            icon_code = data.code;
        } else {
            desc_text = "加载中…";
        }
    } else if (data.valid) {
        std::snprintf(temp_text, sizeof(temp_text), "%.0f°", data.temp_c);
        desc_text = data.desc;
        place_text = data.city;
        if (!data.region.empty()) {
            place_text += "·" + data.region;
        }
        if (data.humidity >= 0) {
            metrics_text += "湿度 " + std::to_string(data.humidity) + "%";
        }
        if (!data.wind_text.empty()) {
            if (!metrics_text.empty())
                metrics_text += " · ";
            metrics_text += data.wind_text;
        }
        if (data.aqi >= 0) {
            if (!metrics_text.empty())
                metrics_text += " · ";
            metrics_text += "AQI " + std::to_string(data.aqi);
        }
        if (!data.fetched.empty()) {
            updated_text = data.fetched.substr(0, 5) + " 更新";
        }
        icon_code = data.code;
    } else {
        place_text = "点右上角刷新获取实时天气";
    }

    SetLabelIfChanged(g_weather_temp, temp_text);
    SetLabelIfChanged(g_weather_desc, desc_text.c_str());
    if (g_weather_place != nullptr && lv_obj_is_valid(g_weather_place)) {
        SetLabelIfChanged(g_weather_place, place_text.c_str());
        lv_obj_set_style_text_color(g_weather_place,
                                    has_error ? ui_theme::Danger() : ui_theme::TextSecondary(), 0);
    }
    SetWeatherGlyph(g_weather_icon, icon_code, 36);
    SetLabelIfChanged(g_weather_metrics,
                      metrics_text.empty() ? "实时天气数据" : metrics_text.c_str());
    SetLabelIfChanged(g_weather_updated, updated_text.empty() ? "待更新" : updated_text.c_str());

    g_weather_return_seconds = weather.SecondsUntilLocalReturn();
    if (g_weather_mode != nullptr && lv_obj_is_valid(g_weather_mode)) {
        char entry[64];
        const std::string city = data.valid ? data.city : weather.City();
        const bool is_temp = g_weather_return_seconds > 0;
        if (is_temp) {
            std::snprintf(entry, sizeof(entry), "临时 %d:%02d", g_weather_return_seconds / 60,
                          g_weather_return_seconds % 60);
        } else {
            std::snprintf(entry, sizeof(entry), "%s · 切换", city.c_str());
        }
        SetLabelIfChanged(g_weather_mode, entry);
        lv_obj_set_style_text_color(
            g_weather_mode, is_temp ? ui_theme::AccentApricot() : ui_theme::AccentForest(), 0);
        if (g_weather_mode_pill != nullptr && lv_obj_is_valid(g_weather_mode_pill)) {
            lv_obj_set_style_bg_color(
                g_weather_mode_pill,
                is_temp ? ui_theme::AccentApricotSoft() : ui_theme::AccentForestSoft(), 0);
            lv_obj_set_style_border_color(
                g_weather_mode_pill,
                is_temp ? ui_theme::AccentApricotBorder() : ui_theme::AccentForestBorder(), 0);
        }
    }

    for (int i = 0; i < kWeatherHours; ++i) {
        if (g_weather_hour_label[i] == nullptr || !lv_obj_is_valid(g_weather_hour_label[i])) {
            continue;
        }
        if (i < static_cast<int>(data.hourly.size())) {
            const auto& h = data.hourly[static_cast<size_t>(i)];
            char t[16];
            std::snprintf(t, sizeof(t), "%.0f°", h.temp_c);
            SetLabelIfChanged(g_weather_hour_label[i], h.label.c_str());
            SetWeatherGlyph(g_weather_hour_icon[i], h.code, 22);
            SetLabelIfChanged(g_weather_hour_temp[i], t);
        } else {
            SetLabelIfChanged(g_weather_hour_label[i], "--");
            SetWeatherGlyph(g_weather_hour_icon[i], -1, 22);
            SetLabelIfChanged(g_weather_hour_temp[i], "--");
        }
    }

    /* 修复原 Bug：用有效初值求真实四天最小/最高温（兼容 0°C 与负温） */
    bool has_range = false;
    double lo = 0.0;
    double hi = 0.0;
    for (const auto& day : data.days) {
        if (!has_range) {
            lo = day.min_c;
            hi = day.max_c;
            has_range = true;
        } else {
            lo = std::min(lo, day.min_c);
            hi = std::max(hi, day.max_c);
        }
    }
    const double span = (has_range && hi > lo) ? (hi - lo) : 1.0;

    for (int i = 0; i < kWeatherDays; ++i) {
        if (g_weather_day_label[i] == nullptr || !lv_obj_is_valid(g_weather_day_label[i])) {
            continue;
        }
        if (i < static_cast<int>(data.days.size())) {
            const auto& day = data.days[static_cast<size_t>(i)];
            char range[32];
            std::snprintf(range, sizeof(range), "%.0f° / %.0f°", day.min_c, day.max_c);
            SetLabelIfChanged(g_weather_day_label[i], day.label.c_str());
            SetWeatherGlyph(g_weather_day_icon[i], day.code, 20);
            SetLabelIfChanged(g_weather_day_range[i], range);
            int x = static_cast<int>((day.min_c - lo) / span * kWeatherBarW);
            int w = static_cast<int>((day.max_c - day.min_c) / span * kWeatherBarW);
            w = std::clamp(w, 12, kWeatherBarW);
            x = std::clamp(x, 0, kWeatherBarW - w);
            lv_obj_set_x(g_weather_day_bar[i], x);
            lv_obj_set_width(g_weather_day_bar[i], w);
            lv_obj_clear_flag(g_weather_day_bar[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            SetLabelIfChanged(g_weather_day_label[i], "--");
            SetWeatherGlyph(g_weather_day_icon[i], -1, 20);
            SetLabelIfChanged(g_weather_day_range[i], "--");
            lv_obj_add_flag(g_weather_day_bar[i], LV_OBJ_FLAG_HIDDEN);
        }
    }

    /* 同步首页天气小卡 */
    SetLabelIfChanged(g_home_weather_city, data.valid ? data.city.c_str() : weather.City().c_str());
    SetLabelIfChanged(g_home_weather_temp, temp_text);
    SetLabelIfChanged(g_home_weather_desc, desc_text.c_str());
    SetWeatherGlyph(g_home_weather_icon, icon_code, kHomeWeatherIconPx);
}

void WeatherSheetHide() {
    if (g_weather_sheet != nullptr && lv_obj_is_valid(g_weather_sheet)) {
        lv_obj_add_flag(g_weather_sheet, LV_OBJ_FLAG_HIDDEN);
    }
}

void OnWeatherRefresh(lv_event_t*) {
    WeatherApp::GetInstance().RequestRefresh(true);
    WeatherRender();
}

void OnWeatherSheetOpen(lv_event_t*) {
    if (g_weather_sheet != nullptr && lv_obj_is_valid(g_weather_sheet)) {
        lv_obj_remove_flag(g_weather_sheet, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(g_weather_sheet);
    }
}

void OnWeatherSheetClose(lv_event_t*) { WeatherSheetHide(); }

void OnWeatherPickCity(lv_event_t* e) {
    const char* city = static_cast<const char*>(lv_event_get_user_data(e));
    if (city != nullptr) {
        WeatherApp::GetInstance().QueryCity(city);
    }
    WeatherSheetHide();
    WeatherRender();
}

void OnWeatherReturnLocal(lv_event_t*) {
    WeatherApp::GetInstance().ReturnToLocal();
    WeatherSheetHide();
    WeatherRender();
}

void OnWeatherSetLocal(lv_event_t*) {
    WeatherApp& w = WeatherApp::GetInstance();
    w.SetLocalCity(w.City());
    WeatherSheetHide();
    WeatherRender();
}

void CreateWeatherPage(lv_obj_t* parent) {
    AddBackground(parent);
    CreateStatusBar(parent);
    CreateHeader(parent, "天气", OnWeatherRefresh, MATERIAL_SYMBOLS_REFRESH);

    /* 1. 实时天气纯白票据主卡（y=90..208，虚线分隔 + 两侧半圆缺口 + 存根指标/城市切换印章） */
    constexpr int kCardX = ui_theme::kPagePadX;
    constexpr int kCardY = 90;
    constexpr int kCardW = ui_theme::kScreenW - ui_theme::kPagePadX * 2;
    constexpr int kCardH = 118;
    constexpr int kDivY = 78;

    lv_obj_t* now = MakeCard(parent, kCardW, kCardH, ui_theme::kRadiusHero);
    lv_obj_set_pos(now, kCardX, kCardY);

    g_weather_temp = MakeDigits(now, "--°", ui_theme::TextPrimary(), 48);
    lv_obj_align(g_weather_temp, LV_ALIGN_TOP_LEFT, 16, 6);

    g_weather_desc = MakeText(now, "加载中…", ui_theme::TextPrimary(), TextSize::kBody, false);
    lv_obj_set_width(g_weather_desc, 224);
    lv_label_set_long_mode(g_weather_desc, LV_LABEL_LONG_DOT);
    lv_obj_align(g_weather_desc, LV_ALIGN_TOP_LEFT, 122, 12);

    g_weather_place =
        MakeText(now, "正在获取…", ui_theme::TextSecondary(), TextSize::kSmall, false);
    lv_obj_set_width(g_weather_place, 224);
    lv_label_set_long_mode(g_weather_place, LV_LABEL_LONG_DOT);
    lv_obj_align(g_weather_place, LV_ALIGN_TOP_LEFT, 122, 42);

    lv_obj_t* icon_bg = MakeRect(now, 54, 54, ui_theme::BgCardCool(), LV_RADIUS_CIRCLE);
    lv_obj_set_style_border_width(icon_bg, ui_theme::kBorderW, 0);
    lv_obj_set_style_border_color(icon_bg, ui_theme::BorderCard(), 0);
    lv_obj_set_style_border_opa(icon_bg, LV_OPA_COVER, 0);
    lv_obj_align(icon_bg, LV_ALIGN_TOP_RIGHT, -16, 11);
    g_weather_icon = CreateWeatherGlyphSlot(icon_bg, 36);
    lv_obj_center(g_weather_icon);
    SetWeatherGlyph(g_weather_icon, 1, 36);

    static const lv_point_precise_t kWeatherDivPts[2] = {{14, 0}, {kCardW - 14, 0}};
    AddTicketDivider(now, parent, kCardX, kCardY, kCardW, kDivY, ui_theme::NotchAtY(kCardY + kDivY),
                     kWeatherDivPts);

    /* 下半部票据存根：左侧天气指标胶囊 + 右侧可点击切换城市印章 */
    lv_obj_t* metrics_pill =
        MakeRect(now, LV_SIZE_CONTENT, 24, ui_theme::BgCardCool(), ui_theme::kRadiusPill);
    lv_obj_set_style_pad_hor(metrics_pill, 10, 0);
    lv_obj_set_style_pad_ver(metrics_pill, 2, 0);
    lv_obj_align(metrics_pill, LV_ALIGN_BOTTOM_LEFT, 14, -8);
    g_weather_metrics =
        MakeText(metrics_pill, "实时天气数据", ui_theme::TextPrimary(), TextSize::kSmall, false);
    lv_obj_set_style_max_width(g_weather_metrics, 272, 0);
    lv_label_set_long_mode(g_weather_metrics, LV_LABEL_LONG_DOT);
    lv_obj_center(g_weather_metrics);

    g_weather_mode_pill =
        MakeRect(now, LV_SIZE_CONTENT, 24, ui_theme::AccentForestSoft(), ui_theme::kRadiusPill);
    lv_obj_set_style_border_width(g_weather_mode_pill, ui_theme::kBorderW, 0);
    lv_obj_set_style_border_color(g_weather_mode_pill, ui_theme::AccentForestBorder(), 0);
    lv_obj_set_style_border_opa(g_weather_mode_pill, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_hor(g_weather_mode_pill, 10, 0);
    lv_obj_set_style_pad_ver(g_weather_mode_pill, 2, 0);
    lv_obj_align(g_weather_mode_pill, LV_ALIGN_BOTTOM_RIGHT, -14, -8);
    EnableClick(g_weather_mode_pill, OnWeatherSheetOpen, nullptr);
    g_weather_mode =
        MakeText(g_weather_mode_pill, "切换城市", ui_theme::AccentForest(), TextSize::kSmall, true);
    lv_obj_set_style_max_width(g_weather_mode, 120, 0);
    lv_label_set_long_mode(g_weather_mode, LV_LABEL_LONG_DOT);
    lv_obj_center(g_weather_mode);

    /* 2. 逐小时预报标题 + 6 枚独立纯白圆角小卡（y=214..308） */
    lv_obj_t* h_title =
        MakeText(parent, "逐小时预报", ui_theme::TextPrimary(), TextSize::kSmall, false);
    lv_obj_set_pos(h_title, 22, 214);
    g_weather_updated = MakeText(parent, "", ui_theme::TextSecondary(), TextSize::kSmall, false);
    lv_obj_align(g_weather_updated, LV_ALIGN_TOP_RIGHT, -22, 214);

    constexpr int kHourW = 68;
    constexpr int kHourGap = 7;
    for (int i = 0; i < kWeatherHours; ++i) {
        lv_obj_t* hc = MakeCard(parent, kHourW, 72, ui_theme::kRadiusInset);
        lv_obj_set_pos(hc, kCardX + i * (kHourW + kHourGap), 236);
        g_weather_hour_label[i] =
            MakeText(hc, "--", ui_theme::TextSecondary(), TextSize::kSmall, true);
        lv_obj_align(g_weather_hour_label[i], LV_ALIGN_TOP_MID, 0, 5);
        g_weather_hour_icon[i] = CreateWeatherGlyphSlot(hc, 22);
        lv_obj_align(g_weather_hour_icon[i], LV_ALIGN_CENTER, 0, 1);
        g_weather_hour_temp[i] =
            MakeText(hc, "--", ui_theme::TextPrimary(), TextSize::kSmall, true);
        lv_obj_align(g_weather_hour_temp[i], LV_ALIGN_BOTTOM_MID, 0, -5);
    }

    /* 3. 未来四天标题 + 纯白票据列表卡（虚线行分隔 + 森林绿温差条，底部安全内缩） */
    lv_obj_t* d_title =
        MakeText(parent, "未来四天", ui_theme::TextPrimary(), TextSize::kSmall, false);
    lv_obj_set_pos(d_title, 22, 314);

    constexpr int kDayCardW = 424;
    lv_obj_t* dcard = MakeCard(parent, kDayCardW, 122, ui_theme::kRadiusHero);
    lv_obj_set_pos(dcard, (ui_theme::kScreenW - kDayCardW) / 2, 336);
    static const lv_point_precise_t kDayRowDivPts[2] = {{14, 0}, {kDayCardW - 14, 0}};
    for (int i = 0; i < kWeatherDays; ++i) {
        const int y = 7 + i * 28;
        g_weather_day_label[i] =
            MakeText(dcard, "--", ui_theme::TextPrimary(), TextSize::kSmall, false);
        lv_obj_set_pos(g_weather_day_label[i], 14, y);
        g_weather_day_icon[i] = CreateWeatherGlyphSlot(dcard, 20);
        lv_obj_set_pos(g_weather_day_icon[i], 64, y - 1);

        lv_obj_t* track =
            MakeRect(dcard, kWeatherBarW, 7, ui_theme::BgCardInset(), ui_theme::kRadiusPill);
        lv_obj_set_pos(track, 108, y + 6);
        g_weather_day_bar[i] =
            MakeRect(track, 60, 7, ui_theme::AccentForest(), ui_theme::kRadiusPill);
        lv_obj_align(g_weather_day_bar[i], LV_ALIGN_LEFT_MID, 0, 0);
        lv_obj_add_flag(g_weather_day_bar[i], LV_OBJ_FLAG_HIDDEN);

        g_weather_day_range[i] =
            MakeText(dcard, "--", ui_theme::TextSecondary(), TextSize::kSmall, false);
        lv_obj_align(g_weather_day_range[i], LV_ALIGN_TOP_RIGHT, -14, y);

        if (i < kWeatherDays - 1) {
            lv_obj_t* sep = lv_line_create(dcard);
            Reset(sep);
            lv_line_set_points(sep, kDayRowDivPts, 2);
            lv_obj_set_pos(sep, 0, y + 23);
            lv_obj_set_style_line_width(sep, 1, 0);
            lv_obj_set_style_line_color(sep, ui_theme::BorderDashed(), 0);
            lv_obj_set_style_line_opa(sep, LV_OPA_COVER, 0);
            lv_obj_set_style_line_dash_width(sep, ui_theme::kTicketDashW, 0);
            lv_obj_set_style_line_dash_gap(sep, ui_theme::kTicketDashGap, 0);
        }
    }

    /* 城市快速选择弹层（内置 8 个常用城市 + 返回本地 + 设为常驻） */
    g_weather_sheet = MakeRect(parent, 480, 480, ui_theme::ModalScrim(), 0, 110);
    lv_obj_set_pos(g_weather_sheet, 0, 0);
    EnableClick(g_weather_sheet, OnWeatherSheetClose, nullptr);

    lv_obj_t* panel = MakeCard(g_weather_sheet, 416, 332, ui_theme::kRadiusHero);
    lv_obj_center(panel);
    EnableClick(panel, nullptr);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_EVENT_BUBBLE);

    lv_obj_t* st = MakeText(panel, "选择城市", ui_theme::TextPrimary(), TextSize::kBody, false);
    lv_obj_set_pos(st, 20, 16);

    static const char* kHotCities[8] = {"北京", "上海", "广州", "深圳",
                                        "杭州", "成都", "武汉", "西安"};
    for (int i = 0; i < 8; ++i) {
        const int col = i % 4;
        const int row = i / 4;
        lv_obj_t* cb = MakeRect(panel, 88, 46, ui_theme::BgCardCool(), ui_theme::kRadiusControl);
        lv_obj_set_style_border_width(cb, ui_theme::kBorderW, 0);
        lv_obj_set_style_border_color(cb, ui_theme::BorderCard(), 0);
        lv_obj_set_style_border_opa(cb, LV_OPA_COVER, 0);
        lv_obj_set_pos(cb, 20 + col * 96, 54 + row * 56);
        EnableClick(cb, OnWeatherPickCity, const_cast<char*>(kHotCities[i]));
        lv_obj_t* cl = MakeText(cb, kHotCities[i], ui_theme::TextPrimary(), TextSize::kBody, true);
        lv_obj_center(cl);
    }

    lv_obj_t* ret_local = MakeGhostButton(panel, 182, 44, "返回本地", OnWeatherReturnLocal, nullptr,
                                          ui_theme::kRadiusInset);
    lv_obj_set_pos(ret_local, 20, 180);
    lv_obj_t* set_local = MakePrimaryButton(panel, 182, 44, "设为常驻", OnWeatherSetLocal, nullptr,
                                            ui_theme::kRadiusInset);
    lv_obj_set_pos(set_local, 214, 180);
    lv_obj_t* close = MakeGhostButton(panel, 376, 44, "关闭", OnWeatherSheetClose, nullptr,
                                      ui_theme::kRadiusInset);
    lv_obj_set_pos(close, 20, 268);

    lv_obj_add_flag(g_weather_sheet, LV_OBJ_FLAG_HIDDEN);

    WeatherRender();
    WeatherApp::GetInstance().RequestRefresh(false);
}

/* ================= 全局复用音量弹层（挂在 OverlayLayer） ================= */
lv_obj_t* g_vol_modal = nullptr;
lv_obj_t* g_vol_digits = nullptr;
lv_obj_t* g_vol_bar = nullptr;
lv_obj_t* g_music_vol_btn_label = nullptr;
lv_obj_t* g_settings_vol_val = nullptr;

music::MusicApp& Music() {
    auto& app = music::MusicApp::Get();
    app.EnsureReady();
    return app;
}

void SyncVolumeLabels() {
    const int vol = Music().Volume();
    char pct[16];
    std::snprintf(pct, sizeof(pct), "%d%%", vol);
    SetLabelIfChanged(g_vol_digits, pct);
    SetLabelIfChanged(g_music_vol_btn_label, pct);
    SetLabelIfChanged(g_settings_vol_val, pct);
    if (g_vol_bar != nullptr && lv_obj_is_valid(g_vol_bar)) {
        lv_obj_set_width(g_vol_bar, std::clamp(vol * 280 / 100, 0, 280));
    }
}

void CloseVolumeModal() {
    if (g_vol_modal != nullptr && lv_obj_is_valid(g_vol_modal)) {
        lv_obj_add_flag(g_vol_modal, LV_OBJ_FLAG_HIDDEN);
    }
}

void OnVolumeStep(lv_event_t* e) {
    const int delta = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    auto& app = Music();
    app.SetVolume(app.Volume() + delta);
    SyncVolumeLabels();
}

void OnVolumeMute(lv_event_t*) {
    auto& app = Music();
    app.SetVolume(app.Volume() > 0 ? 0 : 60);
    SyncVolumeLabels();
}

void OnVolumeClose(lv_event_t*) { CloseVolumeModal(); }

void EnsureVolumeModal() {
    if (g_vol_modal != nullptr && lv_obj_is_valid(g_vol_modal)) {
        return;
    }
    lv_obj_t* host = UiManager::GetInstance().OverlayLayer();
    if (host == nullptr) {
        host = lv_screen_active();
    }
    g_vol_modal = MakeRect(host, 480, 480, ui_theme::ModalScrim(), 0, 110);
    lv_obj_set_pos(g_vol_modal, 0, 0);
    EnableClick(g_vol_modal, OnVolumeClose, nullptr);

    lv_obj_t* card = MakeCard(g_vol_modal, 360, 266, ui_theme::kRadiusHero);
    lv_obj_center(card);
    EnableClick(card, nullptr);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_EVENT_BUBBLE);

    lv_obj_t* t = MakeText(card, "音量调节", ui_theme::TextPrimary(), TextSize::kBody, false);
    lv_obj_set_pos(t, 22, 16);

    g_vol_digits = MakeDigits(card, "60%", ui_theme::TextPrimary(), 48);
    lv_obj_align(g_vol_digits, LV_ALIGN_TOP_MID, 0, 44);

    lv_obj_t* track = MakeRect(card, 280, 8, ui_theme::BgCardInset(), ui_theme::kRadiusPill);
    lv_obj_align(track, LV_ALIGN_TOP_MID, 0, 114);
    g_vol_bar = MakeRect(track, 168, 8, ui_theme::AccentForest(), ui_theme::kRadiusPill);
    lv_obj_align(g_vol_bar, LV_ALIGN_LEFT_MID, 0, 0);

    lv_obj_t* dn = MakeStepButton(card, "-10", OnVolumeStep,
                                  reinterpret_cast<void*>(static_cast<intptr_t>(-10)), 86, 46);
    lv_obj_set_pos(dn, 26, 138);
    lv_obj_t* mute = MakeStepButton(card, "静音", OnVolumeMute, nullptr, 92, 46);
    lv_obj_set_pos(mute, 134, 138);
    lv_obj_t* up = MakeStepButton(card, "+10", OnVolumeStep,
                                  reinterpret_cast<void*>(static_cast<intptr_t>(10)), 86, 46);
    lv_obj_set_pos(up, 248, 138);

    lv_obj_t* done =
        MakePrimaryButton(card, 308, 44, "完成", OnVolumeClose, nullptr, ui_theme::kRadiusInset);
    lv_obj_set_pos(done, 26, 204);

    lv_obj_add_flag(g_vol_modal, LV_OBJ_FLAG_HIDDEN);
}

void OpenVolumeModal() {
    EnsureVolumeModal();
    SyncVolumeLabels();
    if (g_vol_modal != nullptr && lv_obj_is_valid(g_vol_modal)) {
        lv_obj_remove_flag(g_vol_modal, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(g_vol_modal);
    }
}

void OnOpenVolume(lv_event_t*) { OpenVolumeModal(); }

/* ================= 在线音乐 ================= */
constexpr int kMusicWaveBars = 9;
constexpr int kMusicWaveBaseY = 78;

lv_obj_t* g_music_title = nullptr;
lv_obj_t* g_music_artist = nullptr;
lv_obj_t* g_music_duration = nullptr;
lv_obj_t* g_music_position = nullptr;
lv_obj_t* g_music_fill = nullptr;
lv_obj_t* g_music_knob = nullptr;
lv_obj_t* g_music_play_icon = nullptr;
lv_obj_t* g_music_list = nullptr;
lv_obj_t* g_music_waves[kMusicWaveBars] = {};
lv_timer_t* g_music_wave_timer = nullptr;
uint8_t g_music_wave_phase = 0;
std::string g_music_rows_key;
int g_music_seen_revision = -1;

void UpdateMusicWaves(bool playing) {
    static constexpr uint8_t kWavePattern[8][kMusicWaveBars] = {
        {5, 9, 13, 8, 6, 12, 7, 11, 9},  {8, 13, 7, 11, 10, 6, 12, 8, 5},
        {11, 6, 10, 14, 7, 9, 13, 6, 8}, {6, 11, 14, 7, 12, 8, 5, 13, 10},
        {9, 7, 11, 6, 14, 10, 8, 12, 6}, {13, 9, 6, 12, 8, 14, 10, 7, 11},
        {7, 12, 9, 13, 6, 11, 14, 9, 7}, {10, 8, 12, 9, 13, 7, 9, 11, 13},
    };
    const uint8_t* heights = kWavePattern[g_music_wave_phase & 7u];
    for (int i = 0; i < kMusicWaveBars; ++i) {
        lv_obj_t* bar = g_music_waves[i];
        if (bar == nullptr || !lv_obj_is_valid(bar)) {
            continue;
        }
        const int h = playing ? static_cast<int>(heights[i]) : 4;
        lv_obj_set_height(bar, h);
        lv_obj_set_y(bar, kMusicWaveBaseY - h);
        lv_obj_set_style_bg_opa(bar, playing ? LV_OPA_COVER : 88, 0);
    }
}

void UpdateMusicWaveTimerState() {
    if (g_music_wave_timer == nullptr) {
        return;
    }
    const UiManager& ui = UiManager::GetInstance();
    const bool active = ui.IsPageVisible() && ui.CurrentPageId() == "music" &&
                        Music().status() == music::Status::kPlaying;
    if (active) {
        lv_timer_resume(g_music_wave_timer);
    } else {
        lv_timer_pause(g_music_wave_timer);
        UpdateMusicWaves(false);
    }
}

void MusicWaveTimerCb(lv_timer_t*) {
    const UiManager& ui = UiManager::GetInstance();
    if (!ui.IsPageVisible() || ui.CurrentPageId() != "music" ||
        Music().status() != music::Status::kPlaying) {
        UpdateMusicWaveTimerState();
        return;
    }
    ++g_music_wave_phase;
    UpdateMusicWaves(true);
}

void OnMusicTrack(lv_event_t* e) {
    const int index = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    auto& app = Music();
    const bool ok = app.NeedConfirm() ? app.ConfirmCandidate(index) : app.PlayIndex(index);
    if (ok) {
        MusicRender();
    }
}

void OnMusicToggle(lv_event_t*) {
    Music().Toggle();
    MusicRender();
}

void OnMusicPrev(lv_event_t*) {
    Music().Previous();
    MusicRender();
}

void OnMusicNext(lv_event_t*) {
    Music().Next();
    MusicRender();
}

void BuildMusicRows() {
    if (g_music_list == nullptr || !lv_obj_is_valid(g_music_list)) {
        return;
    }
    auto& app = Music();
    const std::vector<music::Track> tracks = app.tracks();
    const int current = app.current_index();

    std::string key = std::to_string(current) + '#';
    for (const auto& track : tracks) {
        key += track.id;
        key += ':';
        key += std::to_string(track.duration_s);
        key += '|';
    }
    if (key == g_music_rows_key && lv_obj_get_child_count(g_music_list) > 0) {
        return;
    }
    g_music_rows_key = key;

    lv_obj_clean(g_music_list);
    constexpr int kRowW = ui_theme::kScreenW - ui_theme::kPagePadX * 2;
    if (tracks.empty()) {
        lv_obj_t* empty_card = MakeCard(g_music_list, kRowW, 82, ui_theme::kRadiusCard);
        lv_obj_set_pos(empty_card, 0, 8);
        lv_obj_t* hint = MakeText(empty_card, "对小智说「播放 青花瓷」开始听歌",
                                  ui_theme::TextSecondary(), TextSize::kSmall, true);
        lv_obj_center(hint);
        return;
    }

    constexpr int kRowH = 62;
    constexpr int kRowGap = 8;
    for (size_t i = 0; i < tracks.size(); ++i) {
        const music::Track& track = tracks[i];
        const bool active = static_cast<int>(i) == current;
        lv_obj_t* row = MakeCard(g_music_list, kRowW, kRowH, ui_theme::kRadiusInset);
        lv_obj_set_pos(row, 0, static_cast<int>(i) * (kRowH + kRowGap));
        if (active) {
            lv_obj_set_style_bg_color(row, ui_theme::AccentSoft(), 0);
            lv_obj_set_style_border_color(row, ui_theme::AccentBorder(), 0);
        }
        EnableClick(row, OnMusicTrack, reinterpret_cast<void*>(static_cast<intptr_t>(i)));

        const lv_color_t dot_colors[4] = {ui_theme::Accent(), ui_theme::TileMintFg(),
                                          ui_theme::TileMistFg(), ui_theme::AccentApricot()};
        lv_obj_t* cover = MakeRect(row, 36, 36, dot_colors[i % 4], 10);
        lv_obj_align(cover, LV_ALIGN_LEFT_MID, 12, 0);
        lv_obj_t* ci =
            MakeIcon20(cover, active ? MATERIAL_SYMBOLS_PLAY_ARROW : MATERIAL_SYMBOLS_MUSIC_NOTE,
                       ui_theme::TextInverse());
        lv_obj_center(ci);

        lv_obj_t* title =
            MakeText(row, track.title.c_str(),
                     active ? ui_theme::Accent() : ui_theme::TextPrimary(), TextSize::kBody, false);
        lv_obj_set_width(title, 304);
        lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
        lv_obj_align(title, LV_ALIGN_TOP_LEFT, 58, 8);

        lv_obj_t* artist = MakeText(row, track.artist.empty() ? "未知歌手" : track.artist.c_str(),
                                    ui_theme::TextSecondary(), TextSize::kSmall, false);
        lv_obj_set_width(artist, 304);
        lv_label_set_long_mode(artist, LV_LABEL_LONG_DOT);
        lv_obj_align(artist, LV_ALIGN_BOTTOM_LEFT, 58, -8);

        const std::string len = track.duration_s > 0
                                    ? music::MusicApp::FormatTime(track.duration_s * 1000)
                                    : std::string("--:--");
        lv_obj_t* dur =
            MakeText(row, len.c_str(), ui_theme::TextSecondary(), TextSize::kSmall, false);
        lv_obj_align(dur, LV_ALIGN_RIGHT_MID, -14, 0);
    }
}

void MusicRender() {
    auto& app = Music();
    g_music_seen_revision = app.Revision();

    const music::Track track = app.current();
    const bool has_track = !track.title.empty();
    SetLabelIfChanged(g_music_title, has_track ? track.title.c_str() : "还没有在播放");

    std::string line;
    if (app.NeedConfirm()) {
        line = "找到多首同名歌曲，请点列表选择";
    } else if (app.status() == music::Status::kSearching) {
        line = "正在搜索曲库…";
    } else if (app.status() == music::Status::kError) {
        line = app.error().empty() ? "播放出错，请重试" : app.error();
    } else if (!has_track) {
        line = "对小智说「播放 青花瓷」开始听歌";
    } else {
        line = track.artist.empty() ? "未知歌手" : track.artist;
        if (app.status() == music::Status::kPaused) {
            line += " · 已暂停";
        } else if (app.status() == music::Status::kBuffering) {
            line += " · 缓冲中…";
        }
    }
    if (g_music_artist != nullptr && lv_obj_is_valid(g_music_artist)) {
        SetLabelIfChanged(g_music_artist, line.c_str());
        lv_obj_set_style_text_color(
            g_music_artist,
            app.status() == music::Status::kError ? ui_theme::Danger() : ui_theme::TextSecondary(),
            0);
    }

    const int duration = app.duration_ms();
    const int position = app.position_ms();
    SetLabelIfChanged(g_music_duration,
                      duration > 0 ? music::MusicApp::FormatTime(duration).c_str() : "--:--");
    SetLabelIfChanged(g_music_position, music::MusicApp::FormatTime(position).c_str());

    constexpr int kTrackW = 412;
    int fill_w = 0;
    if (duration > 0 && position > 0) {
        fill_w = std::clamp(static_cast<int>(static_cast<long long>(kTrackW) * position / duration),
                            0, kTrackW);
    }
    if (g_music_fill != nullptr && lv_obj_is_valid(g_music_fill)) {
        lv_obj_set_width(g_music_fill, fill_w);
    }
    if (g_music_knob != nullptr && lv_obj_is_valid(g_music_knob)) {
        lv_obj_set_x(g_music_knob, 16 + fill_w - 6);
    }

    const bool playing = app.status() == music::Status::kPlaying;
    SetLabelIfChanged(g_music_play_icon,
                      playing ? MATERIAL_SYMBOLS_PAUSE : MATERIAL_SYMBOLS_PLAY_ARROW);

    UpdateMusicWaveTimerState();
    SyncVolumeLabels();
    BuildMusicRows();
}

void CreateMusicPage(lv_obj_t* parent) {
    AddBackground(parent);
    CreateStatusBar(parent);
    CreateHeader(parent, "在线音乐");

    constexpr int kCardX = ui_theme::kPagePadX;
    constexpr int kCardW = ui_theme::kScreenW - ui_theme::kPagePadX * 2;

    /* 1. 正在播放纯白票据主卡（y=92..228，含 9 条动态音符波纹 + 虚线缺口 + 进度条） */
    constexpr int kTicketY = 92;
    constexpr int kTicketH = 136;
    constexpr int kDivY = 88;

    lv_obj_t* ticket = MakeCard(parent, kCardW, kTicketH, ui_theme::kRadiusHero);
    lv_obj_set_pos(ticket, kCardX, kTicketY);

    lv_obj_t* cover = MakeRect(ticket, 58, 58, ui_theme::Accent(), ui_theme::kRadiusInset);
    lv_obj_set_pos(cover, 14, 15);
    lv_obj_t* ci = MakeIcon(cover, MATERIAL_SYMBOLS_MUSIC_NOTE, ui_theme::TextInverse());
    lv_obj_center(ci);

    g_music_title =
        MakeText(ticket, "还没有在播放", ui_theme::TextPrimary(), TextSize::kBody, false);
    lv_obj_set_width(g_music_title, 344);
    lv_label_set_long_mode(g_music_title, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(g_music_title, 84, 12);

    g_music_artist = MakeText(ticket, "对小智说「播放 青花瓷」开始听歌", ui_theme::TextSecondary(),
                              TextSize::kSmall, false);
    lv_obj_set_width(g_music_artist, 344);
    lv_label_set_long_mode(g_music_artist, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(g_music_artist, 84, 38);

    /* 播放态动态 9 根音符波纹条（位于歌手名正下方，暂停/空闲时静止低矮半透明） */
    for (int i = 0; i < kMusicWaveBars; ++i) {
        lv_obj_t* bar = MakeRect(ticket, 4, 4, ui_theme::Accent(), 2, 88);
        lv_obj_set_pos(bar, 84 + i * 7, kMusicWaveBaseY - 4);
        g_music_waves[i] = bar;
    }

    static const lv_point_precise_t kMusicDivPts[2] = {{14, 0}, {kCardW - 14, 0}};
    AddTicketDivider(ticket, parent, kCardX, kTicketY, kCardW, kDivY,
                     ui_theme::NotchAtY(kTicketY + kDivY), kMusicDivPts);

    /* 票据存根内嵌进度条 + 当前/总时长 */
    lv_obj_t* track = MakeRect(ticket, 412, 7, ui_theme::BgCardInset(), ui_theme::kRadiusPill);
    lv_obj_set_pos(track, 16, 100);
    g_music_fill = MakeRect(track, 0, 7, ui_theme::Accent(), ui_theme::kRadiusPill);
    lv_obj_align(g_music_fill, LV_ALIGN_LEFT_MID, 0, 0);

    g_music_knob = MakeRect(ticket, 13, 13, ui_theme::BgCard(), LV_RADIUS_CIRCLE);
    lv_obj_set_style_border_width(g_music_knob, 2, 0);
    lv_obj_set_style_border_color(g_music_knob, ui_theme::Accent(), 0);
    lv_obj_set_style_border_opa(g_music_knob, LV_OPA_COVER, 0);
    lv_obj_set_pos(g_music_knob, 16 - 6, 97);

    g_music_position =
        MakeText(ticket, "00:00", ui_theme::TextSecondary(), TextSize::kSmall, false);
    lv_obj_set_pos(g_music_position, 16, 112);
    g_music_duration =
        MakeText(ticket, "--:--", ui_theme::TextSecondary(), TextSize::kSmall, false);
    lv_obj_align(g_music_duration, LV_ALIGN_TOP_RIGHT, -16, 112);

    /* 2. 居中三键播放控制（上一首 / 播放暂停 / 下一首，已去掉音量按钮） */
    lv_obj_t* prev = MakeCard(parent, 44, 44, LV_RADIUS_CIRCLE);
    lv_obj_set_pos(prev, 152, 240);
    EnableClick(prev, OnMusicPrev, nullptr);
    lv_obj_t* pi = MakeIcon20(prev, MATERIAL_SYMBOLS_SKIP_PREVIOUS, ui_theme::TextPrimary());
    lv_obj_center(pi);

    lv_obj_t* play = MakeRect(parent, 50, 50, ui_theme::Accent(), LV_RADIUS_CIRCLE);
    lv_obj_set_pos(play, 215, 237);
    EnableClick(play, OnMusicToggle, nullptr);
    g_music_play_icon = MakeIcon(play, MATERIAL_SYMBOLS_PLAY_ARROW, ui_theme::TextInverse());
    lv_obj_center(g_music_play_icon);

    lv_obj_t* next = MakeCard(parent, 44, 44, LV_RADIUS_CIRCLE);
    lv_obj_set_pos(next, 284, 240);
    EnableClick(next, OnMusicNext, nullptr);
    lv_obj_t* ni = MakeIcon20(next, MATERIAL_SYMBOLS_SKIP_NEXT, ui_theme::TextPrimary());
    lv_obj_center(ni);

    /* 3. 曲目列表（每行 62px，歌名与歌手留白充裕不重叠） */
    g_music_list = lv_obj_create(parent);
    Reset(g_music_list);
    lv_obj_set_pos(g_music_list, kCardX, 298);
    lv_obj_set_size(g_music_list, kCardW, 164);
    lv_obj_add_flag(g_music_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(g_music_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(g_music_list, LV_SCROLLBAR_MODE_OFF);

    if (g_music_wave_timer == nullptr) {
        g_music_wave_timer = lv_timer_create(MusicWaveTimerCb, 140, nullptr);
        lv_timer_pause(g_music_wave_timer);
    }

    g_music_rows_key.clear();
    MusicRender();
}

/* ================= 学写字（笔顺演示 + 描红练习 + 字典） ================= */
lv_obj_t* g_hanzi_current = nullptr;
lv_obj_t* g_hanzi_pinyin = nullptr;
lv_obj_t* g_hanzi_meta = nullptr;
lv_obj_t* g_hanzi_hint = nullptr;
lv_obj_t* g_hanzi_board = nullptr;
lv_obj_t* g_hanzi_side_panel = nullptr;
lv_obj_t* g_hanzi_dict_card = nullptr;
lv_obj_t* g_hanzi_dict_label = nullptr;
lv_obj_t* g_hanzi_speed_label = nullptr;
lv_obj_t* g_hanzi_mode_btns[4] = {};
lv_obj_t* g_hanzi_mode_labels[4] = {};
lv_obj_t* g_hanzi_btn1_label = nullptr;
lv_obj_t* g_hanzi_btn2_label = nullptr;
hanzi::Canvas* g_hanzi_canvas = nullptr;
lv_timer_t* g_hanzi_timer = nullptr;
bool g_hanzi_touch_active = false;
unsigned g_hanzi_online_revision = 0;
unsigned g_hanzi_dict_revision = 0;
char32_t g_hanzi_dict_scrolled_char = 0;
int g_hanzi_seen_revision = -1;

constexpr hanzi::Mode kUiHanziModes[4] = {hanzi::Mode::kOrder, hanzi::Mode::kTrace,
                                          hanzi::Mode::kWrite, hanzi::Mode::kDict};
constexpr const char* kUiHanziModeNames[4] = {"笔顺", "描红", "写字", "字典"};

void UpdateHanziTimerState() {
    if (g_hanzi_timer == nullptr) {
        return;
    }
    const UiManager& ui = UiManager::GetInstance();
    const bool active =
        ui.IsPageVisible() && ui.CurrentPageId() == "hanzi" && hanzi::Lesson::Get().Playing();
    if (active) {
        lv_timer_resume(g_hanzi_timer);
    } else {
        lv_timer_pause(g_hanzi_timer);
    }
}

void HanziRenderBoard() {
    auto& lesson = hanzi::Lesson::Get();
    if (g_hanzi_canvas == nullptr) {
        return;
    }
    const hanzi::ViewSnapshot view = lesson.View();
    const bool is_order = (view.mode == hanzi::Mode::kOrder);
    const bool is_trace = (view.mode == hanzi::Mode::kTrace);
    const bool is_write = (view.mode == hanzi::Mode::kWrite);
    g_hanzi_canvas->SetGlyph(view.glyph);
    g_hanzi_canvas->SetInk(view.ink);
    /* 笔顺、描红、自由写都显示浅灰参考底字（写字模式更易对照间架结构） */
    g_hanzi_canvas->SetReferenceVisible(is_order || is_trace || is_write);
    /* 仅描红模式显示起笔红点 */
    g_hanzi_canvas->SetShowStartDot(is_trace && view.glyph != nullptr &&
                                    view.stroke_index < view.stroke_count);
    if (is_order && view.stroke_count > 0) {
        if (view.stroke_index < view.stroke_count) {
            g_hanzi_canvas->SetActiveStroke(view.stroke_index);
            g_hanzi_canvas->SetStrokeProgress(view.progress);
        } else {
            g_hanzi_canvas->SetActiveStroke(view.stroke_count);
            g_hanzi_canvas->SetStrokeProgress(1.0f);
        }
    } else if (is_trace && view.stroke_count > 0) {
        if (view.stroke_index < view.stroke_count) {
            g_hanzi_canvas->SetActiveStroke(view.stroke_index);
            g_hanzi_canvas->SetStrokeProgress(1.0f);
        } else {
            g_hanzi_canvas->SetActiveStroke(view.stroke_count);
            g_hanzi_canvas->SetStrokeProgress(1.0f);
        }
    } else {
        g_hanzi_canvas->SetActiveStroke(-1);
        g_hanzi_canvas->SetStrokeProgress(1.0f);
    }
    g_hanzi_canvas->Render();
}

void HanziSync() {
    auto& lesson = hanzi::Lesson::Get();
    lesson.Initialize();
    const hanzi::ViewSnapshot view = lesson.View();
    const bool has_char = (view.current != 0);
    const std::string ch = has_char ? hanzi::ToUtf8(view.current) : "";

    SetLabelIfChanged(g_hanzi_current, has_char ? ch.c_str() : "字");
    if (!has_char) {
        SetLabelIfChanged(g_hanzi_pinyin, "待选字");
        SetLabelIfChanged(g_hanzi_meta, "对小智说「教我写某个字」");
    } else {
        SetLabelIfChanged(g_hanzi_pinyin, !view.pinyin.empty() ? view.pinyin.c_str() : "查询中…");
        std::string meta;
        if (view.info != nullptr && !view.info->radical.empty()) {
            meta += view.info->radical + "部";
        }
        const int strokes = (view.info != nullptr && view.info->stroke_count > 0)
                                ? view.info->stroke_count
                                : view.stroke_count;
        if (strokes > 0) {
            if (!meta.empty()) {
                meta += " · ";
            }
            meta += std::to_string(strokes) + "画";
        }
        if (view.info != nullptr && !view.info->structure.empty()) {
            if (!meta.empty()) {
                meta += " · ";
            }
            meta += view.info->structure;
        }
        if (meta.empty()) {
            meta = "实时获取中…";
        }
        SetLabelIfChanged(g_hanzi_meta, meta.c_str());
    }

    for (int i = 0; i < 4; ++i) {
        if (g_hanzi_mode_btns[i] == nullptr || !lv_obj_is_valid(g_hanzi_mode_btns[i])) {
            continue;
        }
        const bool on = (view.mode == kUiHanziModes[i]);
        lv_obj_set_style_bg_color(g_hanzi_mode_btns[i],
                                  on ? ui_theme::AccentForestSoft() : ui_theme::BgCard(), 0);
        lv_obj_set_style_border_color(g_hanzi_mode_btns[i],
                                      on ? ui_theme::AccentForest() : ui_theme::BorderCard(), 0);
        if (g_hanzi_mode_labels[i] != nullptr && lv_obj_is_valid(g_hanzi_mode_labels[i])) {
            lv_obj_set_style_text_color(g_hanzi_mode_labels[i],
                                        on ? ui_theme::AccentForest() : ui_theme::TextSecondary(),
                                        0);
        }
    }

    const bool playing = lesson.Playing();
    const bool dict_mode = (view.mode == hanzi::Mode::kDict);
    const bool trace_mode = (view.mode == hanzi::Mode::kTrace);
    const bool write_mode = (view.mode == hanzi::Mode::kWrite);
    const hanzi::FetchState fetch_state =
        has_char ? hanzi::GetFetchState(view.current) : hanzi::FetchState::kNone;
    const hanzi::DictFetchState dict_state =
        has_char ? hanzi::GetDictFetchState(view.current) : hanzi::DictFetchState::kNone;
    const bool glyph_missing = (view.glyph == nullptr);

    if (dict_mode) {
        SetLabelIfChanged(g_hanzi_btn1_label, (has_char && view.info == nullptr &&
                                               dict_state == hanzi::DictFetchState::kFailed)
                                                  ? "重新获取"
                                                  : "笔顺演示");
        SetLabelIfChanged(g_hanzi_btn2_label, "描红练习");
    } else if (write_mode) {
        SetLabelIfChanged(g_hanzi_btn1_label, "清空重写");
        SetLabelIfChanged(g_hanzi_btn2_label, "演示此字");
    } else if (!has_char) {
        SetLabelIfChanged(g_hanzi_btn1_label, "自由写字");
        SetLabelIfChanged(g_hanzi_btn2_label, "清空画板");
    } else if (glyph_missing && fetch_state == hanzi::FetchState::kFailed) {
        SetLabelIfChanged(g_hanzi_btn1_label, "重新获取");
        SetLabelIfChanged(g_hanzi_btn2_label, "自由写字");
    } else if (glyph_missing && fetch_state == hanzi::FetchState::kFetching) {
        SetLabelIfChanged(g_hanzi_btn1_label, "获取中…");
        SetLabelIfChanged(g_hanzi_btn2_label, "自由写字");
    } else if (trace_mode) {
        SetLabelIfChanged(g_hanzi_btn1_label, "清空重写");
        SetLabelIfChanged(g_hanzi_btn2_label, "演示此字");
    } else {
        SetLabelIfChanged(g_hanzi_btn1_label, playing ? "暂停" : "播放笔顺");
        SetLabelIfChanged(g_hanzi_btn2_label, "从头重播");
    }

    if (g_hanzi_hint != nullptr && lv_obj_is_valid(g_hanzi_hint)) {
        std::string hint;
        if (!has_char) {
            hint = write_mode ? "米字格内手指滑动自由写字"
                              : "对小智说「教我写某个字」实时获取笔顺与字典";
        } else if (dict_mode) {
            if (view.info != nullptr) {
                hint = "上下滑动阅读完整释义、组词与例句";
            } else if (dict_state == hanzi::DictFetchState::kFailed) {
                hint = "在线字典获取失败，点「重新获取」重试";
            } else {
                hint = "正在实时获取「" + ch + "」的汉语字典…";
            }
        } else if (write_mode) {
            const auto sc = lesson.last_score();
            hint = !sc.reason.empty() ? (sc.reason + " · 自由书写模式") : "米字格内直接手写练习";
        } else if (glyph_missing) {
            hint = (fetch_state == hanzi::FetchState::kFailed)
                       ? ("实时获取「" + ch + "」失败，点「重新获取」重试")
                       : ("正在实时获取「" + ch + "」的笔顺…");
        } else if (trace_mode) {
            const auto sc = lesson.last_score();
            if (!sc.reason.empty()) {
                hint = sc.reason + " · " + lesson.StrokeText();
            } else {
                hint = lesson.StrokeText() + " · 从红点开始描红";
            }
        } else {
            hint = lesson.StrokeText();
            if (playing) {
                hint += " · 正在演示…";
            }
        }
        SetLabelIfChanged(g_hanzi_hint, hint.c_str());
    }

    if (g_hanzi_speed_label != nullptr && lv_obj_is_valid(g_hanzi_speed_label)) {
        const int pct = lesson.SpeedPercent();
        const char* txt = pct == 50 ? "0.5x" : (pct == 200 ? "2x" : "1x");
        SetLabelIfChanged(g_hanzi_speed_label, txt);
    }

    if (g_hanzi_board != nullptr && lv_obj_is_valid(g_hanzi_board)) {
        if (dict_mode) {
            lv_obj_add_flag(g_hanzi_board, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_clear_flag(g_hanzi_board, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (g_hanzi_side_panel != nullptr && lv_obj_is_valid(g_hanzi_side_panel)) {
        if (dict_mode) {
            lv_obj_add_flag(g_hanzi_side_panel, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_clear_flag(g_hanzi_side_panel, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (g_hanzi_dict_card != nullptr && lv_obj_is_valid(g_hanzi_dict_card)) {
        if (dict_mode) {
            std::string text;
            const auto info = view.info;
            if (!has_char) {
                text =
                    "当前还没有选字。\n\n请对小智说「教我写某个字」或「查一下某个字」，"
                    "设备将实时获取笔顺与权威汉语字典内容。";
            } else if (info == nullptr) {
                if (dict_state == hanzi::DictFetchState::kFailed) {
                    text =
                        "「" + ch + "」实时字典获取失败。\n\n请检查网络后点击左下角「重新获取」。";
                } else {
                    text = "正在从百度汉语实时获取「" + ch + "」的拼音、部首、释义、组词与例句…";
                }
            } else {
                text = info->character + "   " + info->pinyin;
                if (!info->radical.empty()) {
                    text += "   ·   部首：" + info->radical;
                }
                if (info->stroke_count > 0) {
                    text += "   ·   " + std::to_string(info->stroke_count) + " 画";
                }
                if (!info->structure.empty()) {
                    text += "\n结构：" + info->structure;
                }
                if (!info->tips.empty()) {
                    text += "\n\n【书写要点】\n" + info->tips[0];
                }
                if (!info->definitions.empty()) {
                    text += "\n\n【基本释义】\n";
                    for (size_t i = 0; i < info->definitions.size(); ++i) {
                        text += std::to_string(i + 1) + ". " + info->definitions[i] + "\n";
                    }
                }
                if (!info->words.empty()) {
                    text += "\n【常用组词】\n";
                    for (size_t i = 0; i < info->words.size(); ++i) {
                        if (i > 0) {
                            text += "   ";
                        }
                        text += info->words[i].word;
                    }
                    text += "\n";
                }
                if (!info->sentences.empty()) {
                    text += "\n【例句】\n";
                    for (const auto& s : info->sentences) {
                        text += "· " + s + "\n";
                    }
                }
                if (!info->source.empty()) {
                    text += "\n数据来源：" + info->source;
                }
            }
            SetLabelIfChanged(g_hanzi_dict_label, text.c_str());
            if (g_hanzi_dict_scrolled_char != view.current) {
                g_hanzi_dict_scrolled_char = view.current;
                lv_obj_scroll_to_y(g_hanzi_dict_card, 0, LV_ANIM_OFF);
            }
            lv_obj_clear_flag(g_hanzi_dict_card, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(g_hanzi_dict_card, LV_OBJ_FLAG_HIDDEN);
        }
    }

    if (!dict_mode) {
        HanziRenderBoard();
    }
    g_hanzi_seen_revision = view.revision;
    UpdateHanziTimerState();
}

void OnHanziModeSelect(lv_event_t* e) {
    const int idx = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    if (idx >= 0 && idx < 4) {
        hanzi::Lesson::Get().SetMode(kUiHanziModes[idx]);
        if (kUiHanziModes[idx] == hanzi::Mode::kDict) {
            hanzi::Lesson::Get().EnsureCurrentFetched();
        }
        HanziSync();
    }
}

void OnHanziSpeed(lv_event_t*) {
    auto& lesson = hanzi::Lesson::Get();
    const int cur = lesson.SpeedPercent();
    lesson.SetSpeedPercent(cur == 100 ? 200 : (cur == 200 ? 50 : 100));
    HanziSync();
}

void OnHanziPrevStroke(lv_event_t*) {
    auto& lesson = hanzi::Lesson::Get();
    if (lesson.mode() == hanzi::Mode::kDict) {
        lesson.SetMode(hanzi::Mode::kOrder);
    }
    lesson.PrevStroke();
    HanziSync();
}

void OnHanziNextStroke(lv_event_t*) {
    auto& lesson = hanzi::Lesson::Get();
    if (lesson.mode() == hanzi::Mode::kDict) {
        lesson.SetMode(hanzi::Mode::kOrder);
    }
    lesson.NextStroke();
    HanziSync();
}

void OnHanziBtn1(lv_event_t*) {
    auto& lesson = hanzi::Lesson::Get();
    const auto mode = lesson.mode();
    const bool has_char = (lesson.Current() != 0);
    if (mode == hanzi::Mode::kDict) {
        if (has_char && lesson.DictInfoSnapshot() == nullptr &&
            hanzi::GetDictFetchState(lesson.Current()) == hanzi::DictFetchState::kFailed) {
            lesson.RetryFetch();
        } else {
            lesson.SetMode(hanzi::Mode::kOrder);
            lesson.PlayAll();
        }
    } else if (mode == hanzi::Mode::kWrite) {
        lesson.ClearInk();
    } else if (!has_char) {
        lesson.SetMode(hanzi::Mode::kWrite);
    } else if (lesson.GlyphSnapshot() == nullptr) {
        lesson.RetryFetch();
    } else if (mode == hanzi::Mode::kTrace) {
        lesson.ClearInk();
    } else {
        if (lesson.Playing()) {
            lesson.Pause();
        } else if (lesson.Finished() || lesson.StrokeIndex() >= lesson.StrokeCount()) {
            lesson.Replay();
        } else if (lesson.StrokeIndex() > 0) {
            lesson.Resume();
        } else {
            lesson.PlayAll();
        }
    }
    HanziSync();
}

void OnHanziBtn2(lv_event_t*) {
    auto& lesson = hanzi::Lesson::Get();
    const auto mode = lesson.mode();
    const bool has_char = (lesson.Current() != 0);
    if (mode == hanzi::Mode::kDict) {
        lesson.SetMode(hanzi::Mode::kTrace);
    } else if (!has_char) {
        lesson.ClearInk();
    } else if (lesson.GlyphSnapshot() == nullptr) {
        lesson.SetMode(hanzi::Mode::kWrite);
    } else if (mode == hanzi::Mode::kTrace || mode == hanzi::Mode::kWrite) {
        lesson.SetMode(hanzi::Mode::kOrder);
        lesson.Replay();
    } else {
        lesson.Replay();
    }
    HanziSync();
}

void OnHanziTouch(lv_event_t* e) {
    if (g_hanzi_canvas == nullptr || !g_hanzi_canvas->ready()) {
        return;
    }
    auto& lesson = hanzi::Lesson::Get();
    const auto mode = lesson.mode();
    if (mode == hanzi::Mode::kDict) {
        return;
    }
    if (mode == hanzi::Mode::kOrder) {
        if (lv_event_get_code(e) == LV_EVENT_PRESSED && !lesson.Playing()) {
            SetLabelIfChanged(g_hanzi_hint, "点上方「描红」或「写字」即可手写练习");
        }
        return;
    }
    const lv_event_code_t code = lv_event_get_code(e);
    if ((code == LV_EVENT_PRESSING || code == LV_EVENT_RELEASED) && !g_hanzi_touch_active) {
        return;
    }
    lv_indev_t* indev = lv_indev_active();
    if (indev == nullptr) {
        return;
    }
    lv_point_t point;
    lv_indev_get_point(indev, &point);
    lv_area_t coords;
    lv_obj_get_coords(g_hanzi_canvas->widget(), &coords);
    const int16_t px = static_cast<int16_t>(point.x - coords.x1);
    const int16_t py = static_cast<int16_t>(point.y - coords.y1);
    const hanzi::Point data = g_hanzi_canvas->ToData(px, py);

    bool stroke_done = false;
    if (code == LV_EVENT_PRESSED) {
        if (g_hanzi_touch_active)
            return;
        g_hanzi_touch_active = true;
        lesson.BeginInk(data.x, data.y);
        g_hanzi_canvas->InkBegin(px, py);
    } else if (code == LV_EVENT_PRESSING) {
        lesson.AddInk(data.x, data.y);
        g_hanzi_canvas->InkAdd(px, py);
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        g_hanzi_touch_active = false;
        lesson.EndInk();
        g_hanzi_canvas->InkEnd();
        stroke_done = true;
    } else {
        return;
    }

    if (stroke_done) {
        HanziSync();
    }
}

/* 33ms（30fps）驱动笔顺动画，配合 RGB565 增量像素表与极小脏区刷新，每帧 <0.3ms，丝滑不卡顿。 */
void HanziAnimTimer(lv_timer_t*) {
    const UiManager& ui = UiManager::GetInstance();
    if (!ui.IsPageVisible() || ui.CurrentPageId() != "hanzi") {
        UpdateHanziTimerState();
        return;
    }
    auto& lesson = hanzi::Lesson::Get();
    if (!lesson.Playing()) {
        UpdateHanziTimerState();
        return;
    }
    lesson.Tick(33);
    HanziRenderBoard();
    if (!lesson.Playing()) {
        HanziSync();
    }
}

void CreateHanziPage(lv_obj_t* parent) {
    AddBackground(parent);
    CreateStatusBar(parent);
    CreateHeader(parent, "学写字");

    hanzi::Lesson::Get().Initialize();

    constexpr int kCardX = ui_theme::kPagePadX;
    constexpr int kCardW = ui_theme::kScreenW - ui_theme::kPagePadX * 2;

    /* 1. 顶部当前字信息栏（纯白卡片 + 尤加利粉彩字块 + 实时印章，无切字按钮） */
    lv_obj_t* info_bar = MakeCard(parent, kCardW, 52, ui_theme::kRadiusCard);
    lv_obj_set_pos(info_bar, kCardX, 88);

    lv_obj_t* glyph_box =
        MakeRect(info_bar, 38, 38, ui_theme::TileEucalyptusBg(), ui_theme::kRadiusControl);
    lv_obj_align(glyph_box, LV_ALIGN_LEFT_MID, 10, 0);
    g_hanzi_current = MakeText(glyph_box, "字", ui_theme::TextPrimary(), TextSize::kTitle, true);
    lv_obj_center(g_hanzi_current);

    g_hanzi_pinyin = MakeText(info_bar, "待选字", ui_theme::AccentForest(), TextSize::kBody, false);
    lv_obj_set_width(g_hanzi_pinyin, 110);
    lv_label_set_long_mode(g_hanzi_pinyin, LV_LABEL_LONG_DOT);
    lv_obj_align(g_hanzi_pinyin, LV_ALIGN_LEFT_MID, 58, 0);

    g_hanzi_meta = MakeText(info_bar, "对小智说「教我写某个字」", ui_theme::TextSecondary(),
                            TextSize::kSmall, false);
    lv_obj_set_width(g_hanzi_meta, 206);
    lv_obj_set_style_text_align(g_hanzi_meta, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_long_mode(g_hanzi_meta, LV_LABEL_LONG_DOT);
    lv_obj_align(g_hanzi_meta, LV_ALIGN_RIGHT_MID, -66, 0);

    lv_obj_t* src_stamp =
        MakeRect(info_bar, 48, 24, ui_theme::AccentForestSoft(), ui_theme::kRadiusPill);
    lv_obj_set_style_border_width(src_stamp, ui_theme::kBorderW, 0);
    lv_obj_set_style_border_color(src_stamp, ui_theme::AccentForestBorder(), 0);
    lv_obj_set_style_border_opa(src_stamp, LV_OPA_COVER, 0);
    lv_obj_align(src_stamp, LV_ALIGN_RIGHT_MID, -10, 0);
    lv_obj_t* src_lbl =
        MakeText(src_stamp, "实时", ui_theme::AccentForest(), TextSize::kSmall, true);
    lv_obj_center(src_lbl);

    /* 2. 四模式切换条：笔顺 / 描红 / 写字 / 字典（4×105 + 3×8 = 444px） */
    for (int i = 0; i < 4; ++i) {
        lv_obj_t* mb = MakeCard(parent, 105, 32, ui_theme::kRadiusControl);
        lv_obj_set_pos(mb, kCardX + i * 113, 146);
        EnableClick(mb, OnHanziModeSelect, reinterpret_cast<void*>(static_cast<intptr_t>(i)));
        g_hanzi_mode_btns[i] = mb;
        g_hanzi_mode_labels[i] =
            MakeText(mb, kUiHanziModeNames[i], ui_theme::TextSecondary(), TextSize::kSmall, true);
        lv_obj_center(g_hanzi_mode_labels[i]);
    }

    /* 3. 212×212 宽大米字格画板 + 右侧快捷控制（左 52 + 216 + 20 + 136 + 右 56 = 480） */
    g_hanzi_board = MakeCard(parent, 216, 216, ui_theme::kRadiusCard);
    lv_obj_set_pos(g_hanzi_board, 52, 184);
    lv_obj_set_style_clip_corner(g_hanzi_board, true, 0);
    lv_obj_clear_flag(g_hanzi_board, LV_OBJ_FLAG_GESTURE_BUBBLE);

    delete g_hanzi_canvas;
    g_hanzi_canvas = new hanzi::Canvas();
    std::string board_error;
    if (g_hanzi_canvas->Attach(g_hanzi_board, 212)) {
        lv_obj_center(g_hanzi_canvas->widget());
        lv_obj_add_flag(g_hanzi_canvas->widget(), LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(g_hanzi_canvas->widget(), LV_OBJ_FLAG_PRESS_LOCK);
        lv_obj_clear_flag(g_hanzi_canvas->widget(), LV_OBJ_FLAG_GESTURE_BUBBLE);
        lv_obj_clear_flag(g_hanzi_canvas->widget(), LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(g_hanzi_canvas->widget(), OnHanziTouch, LV_EVENT_PRESSED, nullptr);
        lv_obj_add_event_cb(g_hanzi_canvas->widget(), OnHanziTouch, LV_EVENT_PRESSING, nullptr);
        lv_obj_add_event_cb(g_hanzi_canvas->widget(), OnHanziTouch, LV_EVENT_RELEASED, nullptr);
        lv_obj_add_event_cb(g_hanzi_canvas->widget(), OnHanziTouch, LV_EVENT_PRESS_LOST, nullptr);
    } else {
        board_error = g_hanzi_canvas->last_error_text();
        delete g_hanzi_canvas;
        g_hanzi_canvas = nullptr;
    }

    /* 右侧快捷控制（速度胶囊 / 上一笔 / 下一笔） */
    g_hanzi_side_panel = lv_obj_create(parent);
    Reset(g_hanzi_side_panel);
    lv_obj_set_pos(g_hanzi_side_panel, 288, 184);
    lv_obj_set_size(g_hanzi_side_panel, 140, 216);

    lv_obj_t* spd =
        MakeRect(g_hanzi_side_panel, 128, 46, ui_theme::AccentForest(), ui_theme::kRadiusPill);
    lv_obj_set_pos(spd, 6, 12);
    EnableClick(spd, OnHanziSpeed, nullptr);
    g_hanzi_speed_label = MakeText(spd, "1x", ui_theme::TextInverse(), TextSize::kBody, true);
    lv_obj_center(g_hanzi_speed_label);

    lv_obj_t* prev_s = MakeGhostButton(g_hanzi_side_panel, 128, 50, "上一笔", OnHanziPrevStroke,
                                       nullptr, ui_theme::kRadiusInset);
    lv_obj_set_pos(prev_s, 6, 78);
    lv_obj_t* next_s = MakeGhostButton(g_hanzi_side_panel, 128, 50, "下一笔", OnHanziNextStroke,
                                       nullptr, ui_theme::kRadiusInset);
    lv_obj_set_pos(next_s, 6, 146);

    /* 字典模式可滚动卡片（必须开启 CLICKABLE + SCROLLABLE 才能响应触摸上下滑动！） */
    g_hanzi_dict_card = MakeCard(parent, kCardW, 216, ui_theme::kRadiusCard);
    lv_obj_set_pos(g_hanzi_dict_card, kCardX, 184);
    lv_obj_add_flag(g_hanzi_dict_card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(g_hanzi_dict_card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(g_hanzi_dict_card, LV_OBJ_FLAG_SCROLL_MOMENTUM);
    lv_obj_clear_flag(g_hanzi_dict_card, LV_OBJ_FLAG_SCROLL_CHAIN_VER);
    lv_obj_clear_flag(g_hanzi_dict_card, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_set_scroll_dir(g_hanzi_dict_card, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(g_hanzi_dict_card, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_style_pad_all(g_hanzi_dict_card, 14, 0);
    g_hanzi_dict_label =
        MakeText(g_hanzi_dict_card, "", ui_theme::TextPrimary(), TextSize::kSmall, false);
    lv_obj_set_width(g_hanzi_dict_label, 408);
    lv_obj_set_height(g_hanzi_dict_label, LV_SIZE_CONTENT);
    lv_label_set_long_mode(g_hanzi_dict_label, LV_LABEL_LONG_WRAP);
    lv_obj_remove_flag(g_hanzi_dict_label, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(g_hanzi_dict_card, LV_OBJ_FLAG_HIDDEN);

    g_hanzi_hint = MakeText(parent, "对小智说「教我写某个字」实时获取笔顺与字典",
                            ui_theme::TextSecondary(), TextSize::kSmall, true);
    lv_obj_set_width(g_hanzi_hint, 432);
    lv_obj_set_style_text_align(g_hanzi_hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(g_hanzi_hint, LV_LABEL_LONG_DOT);
    lv_obj_align(g_hanzi_hint, LV_ALIGN_TOP_MID, 0, 404);

    /* 4. 底部双宽大按钮（无切字按钮，左右内缩 44px 避开 48px 物理圆角） */
    lv_obj_t* b1 = MakePrimaryButton(parent, 190, 40, "播放笔顺", OnHanziBtn1, nullptr,
                                     ui_theme::kRadiusInset);
    lv_obj_set_pos(b1, 44, 424);
    g_hanzi_btn1_label = lv_obj_get_child(b1, 0);

    lv_obj_t* b2 =
        MakeGhostButton(parent, 190, 40, "从头重播", OnHanziBtn2, nullptr, ui_theme::kRadiusInset);
    lv_obj_set_pos(b2, 246, 424);
    g_hanzi_btn2_label = lv_obj_get_child(b2, 0);

    if (g_hanzi_timer == nullptr) {
        g_hanzi_timer = lv_timer_create(HanziAnimTimer, 33, nullptr);
    }
    HanziSync();
    if (!board_error.empty()) {
        SetLabelIfChanged(g_hanzi_hint, board_error.c_str());
    }
}

/* ================= 设置 ================= */
constexpr int kBrightLevels[] = {25, 50, 75, 100};
constexpr int kBrightLevelCount = 4;
/* 自动调暗 / 自动熄屏：0 表示关闭，单位秒；默认 30 秒调暗、60 秒熄屏。 */
constexpr int kDimOptionsSec[] = {0, 15, 30, 60};
constexpr int kDimOptionCount = 4;
constexpr int kOffOptionsSec[] = {0, 30, 60, 120};
constexpr int kOffOptionCount = 4;
constexpr int kDefaultDimSec = 30;
constexpr int kDefaultOffSec = 60;
/* 重力计时四向预设（界面 0/90/180/270 度）：NVS ui/gt_dir0..3，单位分钟，默认 5/10/20/40。 */
constexpr int kGravityMinOptions[] = {1, 3, 5, 10, 15, 20, 30, 40, 60};
constexpr int kGravityMinOptionCount = 9;
constexpr int kDefaultGravityTimerMin[4] = {5, 10, 20, 40};
lv_obj_t* g_bright_value = nullptr;
lv_obj_t* g_dim_value = nullptr;
lv_obj_t* g_off_value = nullptr;
lv_obj_t* g_gt_value[4] = {nullptr, nullptr, nullptr, nullptr};
int g_gt_minutes[4] = {5, 10, 20, 40};
int g_dim_level_index = 2;
int g_off_level_index = 2;
lv_obj_t* g_settings_wifi_sub = nullptr;
lv_obj_t* g_settings_about_sub = nullptr;
lv_obj_t* g_wifi_confirm_modal = nullptr;
lv_obj_t* g_theme_modal = nullptr;
int g_bright_level_index = 2;
AppUi::ReconfigureWifiCallback g_reconfigure_wifi_cb;

void TriggerThemeRebuild();

void CloseThemeModal() {
    if (g_theme_modal != nullptr && lv_obj_is_valid(g_theme_modal)) {
        lv_obj_add_flag(g_theme_modal, LV_OBJ_FLAG_HIDDEN);
    }
}

void OnThemeModalOpen(lv_event_t*) {
    if (g_theme_modal != nullptr && lv_obj_is_valid(g_theme_modal)) {
        lv_obj_remove_flag(g_theme_modal, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(g_theme_modal);
    }
}

void OnThemeModalClose(lv_event_t*) { CloseThemeModal(); }

void OnThemeSelect(lv_event_t* e) {
    const int idx = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    CloseThemeModal();
    if (ui_theme::SetTheme(idx, true)) {
        TriggerThemeRebuild();
    }
}

int BrightnessLevelIndex(int brightness) {
    int idx = 0;
    for (int i = 0; i < kBrightLevelCount; ++i) {
        if (brightness >= kBrightLevels[i])
            idx = i;
    }
    return idx;
}

int IntervalOptionIndex(const int* options, int count, int seconds) {
    for (int i = 0; i < count; ++i) {
        if (options[i] == seconds)
            return i;
    }
    return 0;
}

void FormatIntervalValue(char* buf, size_t size, int seconds) {
    if (seconds <= 0) {
        std::snprintf(buf, size, "关闭");
    } else {
        std::snprintf(buf, size, "%d秒", seconds);
    }
}

void OnDimCycle(lv_event_t*) {
    g_dim_level_index = (g_dim_level_index + 1) % kDimOptionCount;
    const int seconds = kDimOptionsSec[g_dim_level_index];
#ifdef ESP_PLATFORM
    {
        Settings settings("ui", true);
        settings.SetInt("dim_sec", seconds);
    }
    ESP_LOGI(kTag, "auto dim -> %ds", seconds);
#endif
    char buf[16];
    FormatIntervalValue(buf, sizeof(buf), seconds);
    SetLabelIfChanged(g_dim_value, buf);
}

void OnOffCycle(lv_event_t*) {
    g_off_level_index = (g_off_level_index + 1) % kOffOptionCount;
    const int seconds = kOffOptionsSec[g_off_level_index];
#ifdef ESP_PLATFORM
    {
        Settings settings("ui", true);
        settings.SetInt("off_sec", seconds);
    }
    ESP_LOGI(kTag, "auto screen off -> %ds", seconds);
#endif
    char buf[16];
    FormatIntervalValue(buf, sizeof(buf), seconds);
    SetLabelIfChanged(g_off_value, buf);
}

/* 重力计时预设行：点击循环切换该方向（0°/90°/180°/270°）的倒计时时长（分钟）。 */
void OnGravityTimerCycle(lv_event_t* e) {
    const int q = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    int idx = 0;
    for (int i = 0; i < kGravityMinOptionCount; ++i) {
        if (kGravityMinOptions[i] == g_gt_minutes[q]) {
            idx = i;
        }
    }
    idx = (idx + 1) % kGravityMinOptionCount;
    g_gt_minutes[q] = kGravityMinOptions[idx];
#ifdef ESP_PLATFORM
    {
        char key[16];
        std::snprintf(key, sizeof(key), "gt_dir%d", q);
        Settings settings("ui", true);
        settings.SetInt(key, g_gt_minutes[q]);
    }
    ESP_LOGI(kTag, "gravity timer dir%d -> %d min", q, g_gt_minutes[q]);
#endif
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%d分钟", g_gt_minutes[q]);
    SetLabelIfChanged(g_gt_value[q], buf);
}

void OnWifiSwitchToggle(lv_event_t* e) {
    auto* sw = static_cast<lv_obj_t*>(lv_event_get_target(e));
    if (sw == nullptr)
        return;
    const bool on = !SwitchState(sw);
    SetSwitchState(sw, on);
#ifdef ESP_PLATFORM
    if (on) {
        WifiManager::GetInstance().StartStation();
    } else {
        WifiManager::GetInstance().StopStation();
    }
    Settings settings("ui", true);
    settings.SetBool("wifi_enabled", on);
    ESP_LOGI(kTag, "wifi switch -> %s", on ? "on" : "off");
#endif
}

void OnBrightnessCycle(lv_event_t*) {
    g_bright_level_index = (g_bright_level_index + 1) % kBrightLevelCount;
    const int level = kBrightLevels[g_bright_level_index];
#ifdef ESP_PLATFORM
    if (Backlight* backlight = Board::GetInstance().GetBacklight()) {
        backlight->SetBrightness(static_cast<uint8_t>(level), true);
    }
#endif
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%d%%", level);
    SetLabelIfChanged(g_bright_value, buf);
}

void CloseWifiConfirmModal() {
    if (g_wifi_confirm_modal != nullptr && lv_obj_is_valid(g_wifi_confirm_modal)) {
        lv_obj_add_flag(g_wifi_confirm_modal, LV_OBJ_FLAG_HIDDEN);
    }
}

void OnWifiReconfigAsk(lv_event_t*) {
    if (g_wifi_confirm_modal != nullptr && lv_obj_is_valid(g_wifi_confirm_modal)) {
        lv_obj_remove_flag(g_wifi_confirm_modal, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(g_wifi_confirm_modal);
    }
}

void OnWifiReconfigCancel(lv_event_t*) { CloseWifiConfirmModal(); }

void OnWifiReconfigConfirm(lv_event_t*) {
    CloseWifiConfirmModal();
#ifdef ESP_PLATFORM
    Application::GetInstance().Schedule([]() {
        if (g_reconfigure_wifi_cb) {
            g_reconfigure_wifi_cb();
        } else {
            ESP_LOGW(kTag, "Reconfigure Wi-Fi callback not registered");
        }
    });
#endif
}

void RefreshSettingsLive() {
    if (g_settings_wifi_sub != nullptr && lv_obj_is_valid(g_settings_wifi_sub)) {
#ifdef ESP_PLATFORM
        auto& wm = WifiManager::GetInstance();
        if (wm.IsConfigMode()) {
            SetLabelIfChanged(g_settings_wifi_sub, "配网热点模式");
        } else if (wm.IsConnected()) {
            std::string s = wm.GetSsid();
            if (!s.empty()) {
                s += " · " + wm.GetIpAddress();
            } else {
                s = "已连接";
            }
            SetLabelIfChanged(g_settings_wifi_sub, s.c_str());
        } else {
            SetLabelIfChanged(g_settings_wifi_sub, "未连接");
        }
#else
        SetLabelIfChanged(g_settings_wifi_sub, "模拟器网络");
#endif
    }
    if (g_settings_about_sub != nullptr && lv_obj_is_valid(g_settings_about_sub)) {
#ifdef ESP_PLATFORM
        char buf[64];
        std::snprintf(buf, sizeof(buf), "v2.6.0 · RAM %uK/PSRAM %uK",
                      static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                      static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
        SetLabelIfChanged(g_settings_about_sub, buf);
#else
        SetLabelIfChanged(g_settings_about_sub, "v2.6.0 · 480×480 模拟器");
#endif
    }
    SyncVolumeLabels();
}

/* 设置页内容字号：与页头“设置”标题一致（32px）。真机以 30px 全量字库为基准等比缩放，
 * pivot_x_pct 为水平缩放锚点（0 左对齐、50 居中、100 右对齐），避免缩放后左右偏移。 */
constexpr int kSettingsTextPx = 32;
/* 32px 大字行盒上下留白不对称（字面墨迹在行盒中偏上），按行盒中心对齐会让字看起来偏上、
 * 底部边距偏大。这里额外下移，使墨迹视觉中心落在条目正中：
 * 真机 Noto 30px 放大到 32px 后墨迹中心比行盒中心高约 4.8px（+5px）；
 * 模拟器实测墨迹中心比行盒中心高约 3.5px（+4px）。 */
#ifdef ESP_PLATFORM
constexpr int kSettingsTextDy = 5;
#else
constexpr int kSettingsTextDy = 4;
#endif
/* 条目内小字（状态/版本信息）底部与大字的底部对齐：在“小字行盒底对齐大字行盒底”基础上
 * 上移的像素数，抵消两种字号行盒下沉留白差异，使墨迹底边一致。
 * 真机大字用 Noto 30px 字库放大到 32px：汉字墨迹底边距行盒底约 12.3px；
 * 16px 小字汉字墨迹底边距行盒底约 7px，需再上移 6px 才与大字底边齐平；
 * 版本串以数字/字母为主（墨迹底边更高），按 -4px 对齐。
 * 模拟器使用 Windows 字体，字面下探与真机不同：-4px 实测大小字底边一致。 */
#ifdef ESP_PLATFORM
constexpr int kSettingsSubBottomDy = -6;
constexpr int kSettingsAboutSubBottomDy = -4;
#else
constexpr int kSettingsSubBottomDy = -4;
constexpr int kSettingsAboutSubBottomDy = -4;
#endif
lv_obj_t* MakeSettingsText(lv_obj_t* parent, const char* text, lv_color_t color,
                           int pivot_x_pct) {
    return MakeHomeTextPx(parent, text, color, kSettingsTextPx, pivot_x_pct, 50);
}

void CreateSettingsPage(lv_obj_t* parent) {
    AddBackground(parent);
    CreateStatusBar(parent);
    CreateHeader(parent, "设置");

#ifdef ESP_PLATFORM
    if (Backlight* bl = Board::GetInstance().GetBacklight()) {
        g_bright_level_index = BrightnessLevelIndex(bl->brightness());
    }
    {
        Settings ui_settings("ui", false);
        g_dim_level_index = IntervalOptionIndex(
            kDimOptionsSec, kDimOptionCount, ui_settings.GetInt("dim_sec", kDefaultDimSec));
        g_off_level_index = IntervalOptionIndex(
            kOffOptionsSec, kOffOptionCount, ui_settings.GetInt("off_sec", kDefaultOffSec));
        for (int i = 0; i < 4; ++i) {
            char key[16];
            std::snprintf(key, sizeof(key), "gt_dir%d", i);
            g_gt_minutes[i] = ui_settings.GetInt(key, kDefaultGravityTimerMin[i]);
        }
    }
#else
    g_dim_level_index = IntervalOptionIndex(kDimOptionsSec, kDimOptionCount, kDefaultDimSec);
    g_off_level_index = IntervalOptionIndex(kOffOptionsSec, kOffOptionCount, kDefaultOffSec);
#endif

    constexpr int kCardX = ui_theme::kPagePadX;
    constexpr int kCardW = ui_theme::kScreenW - ui_theme::kPagePadX * 2;

    lv_obj_t* list = lv_obj_create(parent);
    Reset(list);
    lv_obj_set_pos(list, kCardX, 90);
    lv_obj_set_size(list, kCardW, 368);
    lv_obj_add_flag(list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_pad_bottom(list, 18, 0);

    int y = 0;
    constexpr int row_h = 62;
    constexpr int gap = 8;

    /* 每条前面的图标随 32px 文字同步放大：48×48 图标盒 + 30px 原生矢量图标 */
    auto make_icon_box = [](lv_obj_t* row, const char* sym, lv_color_t bg, lv_color_t fg) {
        lv_obj_t* box = MakeRect(row, 48, 48, bg, ui_theme::kRadiusInset);
        lv_obj_align(box, LV_ALIGN_LEFT_MID, 10, 0);
        lv_obj_t* ic = MakeIcon(box, sym, fg);
        lv_obj_center(ic);
    };

    /* 0. 界面主题（支持 6 套主题，NVS 持久化） */
    lv_obj_t* theme_row = MakeCard(list, kCardW, row_h, ui_theme::kRadiusCard);
    lv_obj_set_pos(theme_row, 0, y);
    y += row_h + gap;
    EnableClick(theme_row, OnThemeModalOpen, nullptr);
    lv_obj_t* theme_box =
        MakeRect(theme_row, 48, 48, ui_theme::AccentSoft(), ui_theme::kRadiusInset);
    lv_obj_align(theme_box, LV_ALIGN_LEFT_MID, 10, 0);
    lv_obj_t* theme_dot = MakeRect(theme_box, 24, 24, ui_theme::Accent(), LV_RADIUS_CIRCLE);
    lv_obj_set_style_border_width(theme_dot, 2, 0);
    lv_obj_set_style_border_color(theme_dot, ui_theme::TextInverse(), 0);
    lv_obj_set_style_border_opa(theme_dot, LV_OPA_COVER, 0);
    lv_obj_center(theme_dot);

    lv_obj_t* th_t = MakeSettingsText(theme_row, "界面主题", ui_theme::TextPrimary(), 0);
    lv_obj_align(th_t, LV_ALIGN_LEFT_MID, 66, kSettingsTextDy);
    lv_obj_t* th_val = MakeSettingsText(theme_row, ui_theme::CurrentName(), ui_theme::Accent(), 100);
    lv_obj_align(th_val, LV_ALIGN_RIGHT_MID, -40, kSettingsTextDy);
    lv_obj_t* th_a =
        MakeIcon20(theme_row, MATERIAL_SYMBOLS_KEYBOARD_ARROW_RIGHT, ui_theme::TextSecondary());
    lv_obj_align(th_a, LV_ALIGN_RIGHT_MID, -12, 0);

    /* 1. Wi-Fi：状态文字缩小到 16px 并紧跟在“Wi-Fi 网络”后面，整行与图标垂直居中 */
    lv_obj_t* wifi_row = MakeCard(list, kCardW, row_h, ui_theme::kRadiusCard);
    lv_obj_set_pos(wifi_row, 0, y);
    y += row_h + gap;
    make_icon_box(wifi_row, MATERIAL_SYMBOLS_WIFI, ui_theme::TileSageBg(), ui_theme::TileSageFg());
    lv_obj_t* wt = MakeSettingsText(wifi_row, "Wi-Fi 网络", ui_theme::TextPrimary(), 0);
    lv_obj_align(wt, LV_ALIGN_LEFT_MID, 66, kSettingsTextDy);
    g_settings_wifi_sub = MakeText(wifi_row, "检查中…", ui_theme::TextSecondary(),
                                   TextSize::kBody, false);
    lv_label_set_long_mode(g_settings_wifi_sub, LV_LABEL_LONG_DOT);
    {
        /* 标题用 30px 字库缩放渲染，布局宽度仍是基准宽度：按 32px 视觉右缘补足偏移 */
        lv_point_t tsz{0, 0};
        lv_text_get_size(&tsz, "Wi-Fi 网络",
                         lv_obj_get_style_text_font(wt, LV_PART_MAIN), 0, 0, 480,
                         LV_TEXT_FLAG_NONE);
#ifdef ESP_PLATFORM
        const int grow = tsz.x * (kSettingsTextPx - 30) / 30;
#else
        const int grow = 0;
#endif
        const int sub_x = 66 + tsz.x + grow + 8;
        lv_obj_set_width(g_settings_wifi_sub, 444 - 14 - 48 - 8 - sub_x); /* 右侧给开关留位 */
        /* 小字写在大字右侧，且小字底部与大字的底部对齐 */
        lv_obj_align_to(g_settings_wifi_sub, wt, LV_ALIGN_OUT_RIGHT_BOTTOM, grow + 8,
                        kSettingsSubBottomDy);
    }
#ifdef ESP_PLATFORM
    Settings ui_settings("ui", false);
    const bool wifi_enabled = ui_settings.GetBool("wifi_enabled", true);
#else
    const bool wifi_enabled = true;
#endif
    lv_obj_t* wsw = MakeSwitch(wifi_row, wifi_enabled, OnWifiSwitchToggle);
    lv_obj_align(wsw, LV_ALIGN_RIGHT_MID, -14, 0);

    /* 2. 音量 */
    lv_obj_t* vol_row = MakeCard(list, kCardW, row_h, ui_theme::kRadiusCard);
    lv_obj_set_pos(vol_row, 0, y);
    y += row_h + gap;
    EnableClick(vol_row, OnOpenVolume, nullptr);
    make_icon_box(vol_row, MATERIAL_SYMBOLS_VOLUME_UP, ui_theme::TileMintBg(),
                  ui_theme::TileMintFg());
    lv_obj_t* vt = MakeSettingsText(vol_row, "音量调节", ui_theme::TextPrimary(), 0);
    lv_obj_align(vt, LV_ALIGN_LEFT_MID, 66, kSettingsTextDy);
    g_settings_vol_val = MakeSettingsText(vol_row, "60%", ui_theme::AccentForest(), 100);
    lv_obj_align(g_settings_vol_val, LV_ALIGN_RIGHT_MID, -40, kSettingsTextDy);
    lv_obj_t* va =
        MakeIcon20(vol_row, MATERIAL_SYMBOLS_KEYBOARD_ARROW_RIGHT, ui_theme::TextSecondary());
    lv_obj_align(va, LV_ALIGN_RIGHT_MID, -12, 0);

    /* 3. 亮度 */
    lv_obj_t* bright_row = MakeCard(list, kCardW, row_h, ui_theme::kRadiusCard);
    lv_obj_set_pos(bright_row, 0, y);
    y += row_h + gap;
    EnableClick(bright_row, OnBrightnessCycle, nullptr);
    make_icon_box(bright_row, MATERIAL_SYMBOLS_BRIGHTNESS_6, ui_theme::TileButterBg(),
                  ui_theme::TileButterFg());
    lv_obj_t* bt = MakeSettingsText(bright_row, "屏幕亮度", ui_theme::TextPrimary(), 0);
    lv_obj_align(bt, LV_ALIGN_LEFT_MID, 66, kSettingsTextDy);
    char bbuf[16];
    std::snprintf(bbuf, sizeof(bbuf), "%d%%", kBrightLevels[g_bright_level_index]);
    g_bright_value = MakeSettingsText(bright_row, bbuf, ui_theme::AccentForest(), 100);
    lv_obj_align(g_bright_value, LV_ALIGN_RIGHT_MID, -40, kSettingsTextDy);
    lv_obj_t* ba =
        MakeIcon20(bright_row, MATERIAL_SYMBOLS_KEYBOARD_ARROW_RIGHT, ui_theme::TextSecondary());
    lv_obj_align(ba, LV_ALIGN_RIGHT_MID, -12, 0);

    /* 3.1 自动调暗：空闲多久后降低背光亮度（0=关闭，默认 30 秒） */
    lv_obj_t* dim_row = MakeCard(list, kCardW, row_h, ui_theme::kRadiusCard);
    lv_obj_set_pos(dim_row, 0, y);
    y += row_h + gap;
    EnableClick(dim_row, OnDimCycle, nullptr);
    make_icon_box(dim_row, MATERIAL_SYMBOLS_SCHEDULE, ui_theme::TileMistBg(),
                  ui_theme::TileMistFg());
    lv_obj_t* dmt = MakeSettingsText(dim_row, "自动调暗", ui_theme::TextPrimary(), 0);
    lv_obj_align(dmt, LV_ALIGN_LEFT_MID, 66, kSettingsTextDy);
    char dbuf[16];
    FormatIntervalValue(dbuf, sizeof(dbuf), kDimOptionsSec[g_dim_level_index]);
    g_dim_value = MakeSettingsText(dim_row, dbuf, ui_theme::AccentForest(), 100);
    lv_obj_align(g_dim_value, LV_ALIGN_RIGHT_MID, -40, kSettingsTextDy);
    lv_obj_t* da =
        MakeIcon20(dim_row, MATERIAL_SYMBOLS_KEYBOARD_ARROW_RIGHT, ui_theme::TextSecondary());
    lv_obj_align(da, LV_ALIGN_RIGHT_MID, -12, 0);

    /* 3.2 自动熄屏：空闲多久后关闭显示面板（0=关闭，默认 60 秒） */
    lv_obj_t* off_row = MakeCard(list, kCardW, row_h, ui_theme::kRadiusCard);
    lv_obj_set_pos(off_row, 0, y);
    y += row_h + gap;
    EnableClick(off_row, OnOffCycle, nullptr);
    make_icon_box(off_row, MATERIAL_SYMBOLS_POWER_SETTINGS_NEW, ui_theme::TileApricotBg(),
                  ui_theme::TileApricotFg());
    lv_obj_t* oft = MakeSettingsText(off_row, "自动熄屏", ui_theme::TextPrimary(), 0);
    lv_obj_align(oft, LV_ALIGN_LEFT_MID, 66, kSettingsTextDy);
    char obuf[16];
    FormatIntervalValue(obuf, sizeof(obuf), kOffOptionsSec[g_off_level_index]);
    g_off_value = MakeSettingsText(off_row, obuf, ui_theme::AccentForest(), 100);
    lv_obj_align(g_off_value, LV_ALIGN_RIGHT_MID, -40, kSettingsTextDy);
    lv_obj_t* oa =
        MakeIcon20(off_row, MATERIAL_SYMBOLS_KEYBOARD_ARROW_RIGHT, ui_theme::TextSecondary());
    lv_obj_align(oa, LV_ALIGN_RIGHT_MID, -12, 0);

    /* 3.3 重力计时预设：四个屏幕方向各自点击循环切换倒计时时长（分钟，默认 5/10/20/40） */
    static constexpr const char* kGravityRowTitle[4] = {"重力计时·0°", "重力计时·90°",
                                                        "重力计时·180°", "重力计时·270°"};
    for (int i = 0; i < 4; ++i) {
        lv_obj_t* gt_row = MakeCard(list, kCardW, row_h, ui_theme::kRadiusCard);
        lv_obj_set_pos(gt_row, 0, y);
        y += row_h + gap;
        EnableClick(gt_row, OnGravityTimerCycle,
                    reinterpret_cast<void*>(static_cast<intptr_t>(i)));
        make_icon_box(gt_row, MATERIAL_SYMBOLS_REFRESH, ui_theme::TileEucalyptusBg(),
                      ui_theme::TileEucalyptusFg());
        lv_obj_t* gt_t = MakeSettingsText(gt_row, kGravityRowTitle[i], ui_theme::TextPrimary(), 0);
        lv_obj_align(gt_t, LV_ALIGN_LEFT_MID, 66, kSettingsTextDy);
        char gbuf[16];
        std::snprintf(gbuf, sizeof(gbuf), "%d分钟", g_gt_minutes[i]);
        g_gt_value[i] = MakeSettingsText(gt_row, gbuf, ui_theme::AccentForest(), 100);
        lv_obj_align(g_gt_value[i], LV_ALIGN_RIGHT_MID, -40, kSettingsTextDy);
        lv_obj_t* ga =
            MakeIcon20(gt_row, MATERIAL_SYMBOLS_KEYBOARD_ARROW_RIGHT, ui_theme::TextSecondary());
        lv_obj_align(ga, LV_ALIGN_RIGHT_MID, -12, 0);
    }

    /* 4. 重新配网 */
    lv_obj_t* reconfig = MakeCard(list, kCardW, row_h, ui_theme::kRadiusCard);
    lv_obj_set_pos(reconfig, 0, y);
    y += row_h + gap;
    EnableClick(reconfig, OnWifiReconfigAsk, nullptr);
    make_icon_box(reconfig, MATERIAL_SYMBOLS_SETTINGS, ui_theme::TileApricotBg(),
                  ui_theme::TileApricotFg());
    lv_obj_t* rt = MakeSettingsText(reconfig, "重新配置 Wi-Fi", ui_theme::TextPrimary(), 0);
    lv_obj_align(rt, LV_ALIGN_LEFT_MID, 66, kSettingsTextDy);
    lv_obj_t* ra =
        MakeIcon20(reconfig, MATERIAL_SYMBOLS_KEYBOARD_ARROW_RIGHT, ui_theme::TextSecondary());
    lv_obj_align(ra, LV_ALIGN_RIGHT_MID, -12, 0);

    /* 5. 全部功能 */
    lv_obj_t* all = MakeCard(list, kCardW, row_h, ui_theme::kRadiusCard);
    lv_obj_set_pos(all, 0, y);
    y += row_h + gap;
    EnableClick(all, OnNavTo, const_cast<char*>("launcher"));
    make_icon_box(all, MATERIAL_SYMBOLS_EXPLORE, ui_theme::TileMistBg(), ui_theme::TileMistFg());
    lv_obj_t* at = MakeSettingsText(all, "全部功能", ui_theme::TextPrimary(), 0);
    lv_obj_align(at, LV_ALIGN_LEFT_MID, 66, kSettingsTextDy);
    lv_obj_t* aa =
        MakeIcon20(all, MATERIAL_SYMBOLS_KEYBOARD_ARROW_RIGHT, ui_theme::TextSecondary());
    lv_obj_align(aa, LV_ALIGN_RIGHT_MID, -12, 0);

    /* 6. 关于设备：行高与其他条目一致（62px），标题字号也与其他条目一致（32px），
     * 版本信息小字紧跟在标题后同一行，且小字底部与大字底部对齐 */
    lv_obj_t* about = MakeCard(list, kCardW, row_h, ui_theme::kRadiusCard);
    lv_obj_set_pos(about, 0, y);
    make_icon_box(about, MATERIAL_SYMBOLS_INFO, ui_theme::TileEucalyptusBg(),
                  ui_theme::TileEucalyptusFg());
    lv_obj_t* abt = MakeSettingsText(about, "关于小智", ui_theme::TextPrimary(), 0);
    lv_obj_align(abt, LV_ALIGN_LEFT_MID, 66, kSettingsTextDy);
    g_settings_about_sub = MakeText(about, "v2.6.0", ui_theme::TextSecondary(),
                                    TextSize::kBody, false);
    lv_label_set_long_mode(g_settings_about_sub, LV_LABEL_LONG_DOT);
    {
        /* 标题以 30px 字库缩放渲染，按 32px 视觉右缘修正后缀小字的起点 */
        lv_point_t tsz{0, 0};
        lv_text_get_size(&tsz, "关于小智",
                         lv_obj_get_style_text_font(abt, LV_PART_MAIN), 0, 0, 480,
                         LV_TEXT_FLAG_NONE);
#ifdef ESP_PLATFORM
        const int grow = tsz.x * (kSettingsTextPx - 30) / 30;
#else
        const int grow = 0;
#endif
        const int sub_x = 66 + tsz.x + grow + 4;
        lv_obj_set_width(g_settings_about_sub, 444 - 4 - sub_x);
        lv_obj_align_to(g_settings_about_sub, abt, LV_ALIGN_OUT_RIGHT_BOTTOM, grow + 4,
                        kSettingsAboutSubBottomDy);
    }

    /* 重新配网二次确认弹层 */
    g_wifi_confirm_modal = MakeRect(parent, 480, 480, ui_theme::ModalScrim(), 0, 110);
    lv_obj_set_pos(g_wifi_confirm_modal, 0, 0);
    EnableClick(g_wifi_confirm_modal, OnWifiReconfigCancel, nullptr);

    lv_obj_t* card = MakeCard(g_wifi_confirm_modal, 376, 200, ui_theme::kRadiusHero);
    lv_obj_center(card);
    EnableClick(card, nullptr);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_EVENT_BUBBLE);

    lv_obj_t* ct = MakeText(card, "重新配置 Wi-Fi", ui_theme::TextPrimary(), TextSize::kBody, true);
    lv_obj_align(ct, LV_ALIGN_TOP_MID, 0, 20);
    lv_obj_t* cd = MakeText(card, "将断开当前网络并开启配网热点，是否继续？",
                            ui_theme::TextSecondary(), TextSize::kSmall, false);
    lv_obj_set_width(cd, 330);
    lv_label_set_long_mode(cd, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(cd, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(cd, LV_ALIGN_CENTER, 0, -6);

    lv_obj_t* cc = MakeGhostButton(card, 158, 44, "取消", OnWifiReconfigCancel, nullptr,
                                   ui_theme::kRadiusInset);
    lv_obj_set_pos(cc, 22, 136);
    lv_obj_t* ok = MakePrimaryButton(card, 158, 44, "确认配网", OnWifiReconfigConfirm, nullptr,
                                     ui_theme::kRadiusInset);
    lv_obj_set_pos(ok, 196, 136);

    lv_obj_add_flag(g_wifi_confirm_modal, LV_OBJ_FLAG_HIDDEN);

    /* 6 套主题选择弹层（2×3 网格，每张卡自带主题真实底色预览） */
    g_theme_modal = MakeRect(parent, 480, 480, ui_theme::ModalScrim(), 0, 130);
    lv_obj_set_pos(g_theme_modal, 0, 0);
    EnableClick(g_theme_modal, OnThemeModalClose, nullptr);

    lv_obj_t* tcard = MakeCard(g_theme_modal, 420, 396, ui_theme::kRadiusHero);
    lv_obj_center(tcard);
    EnableClick(tcard, nullptr);
    lv_obj_clear_flag(tcard, LV_OBJ_FLAG_EVENT_BUBBLE);

    lv_obj_t* th_title =
        MakeText(tcard, "选择界面主题", ui_theme::TextPrimary(), TextSize::kBody, false);
    lv_obj_set_pos(th_title, 20, 16);

    const int cur_theme = ui_theme::CurrentIndex();
    for (int i = 0; i < ui_theme::kThemeCount; ++i) {
        const ui_theme::Palette& pal = ui_theme::PaletteAt(i);
        const bool selected = (i == cur_theme);
        const int col = i % 2;
        const int row = i / 2;
        constexpr int opt_w = 186;
        constexpr int opt_h = 84;
        lv_obj_t* opt = MakeRect(tcard, opt_w, opt_h,
                                 lv_color_hex(selected ? pal.accent_soft : pal.bg_card), 14);
        lv_obj_set_style_border_width(opt, selected ? 2 : 1, 0);
        lv_obj_set_style_border_color(opt, lv_color_hex(selected ? pal.accent : pal.border_card),
                                      0);
        lv_obj_set_style_border_opa(opt, LV_OPA_COVER, 0);
        ui_theme::ApplyNoShadow(opt);
        lv_obj_set_pos(opt, 18 + col * (opt_w + 12), 52 + row * (opt_h + 10));
        EnableClick(opt, OnThemeSelect, reinterpret_cast<void*>(static_cast<intptr_t>(i)));

        /* 双色预览圆点（顶色渐变底 + 内圈强调色） */
        lv_obj_t* outer = MakeRect(opt, 30, 30, lv_color_hex(pal.bg_top), LV_RADIUS_CIRCLE);
        lv_obj_set_style_border_width(outer, 1, 0);
        lv_obj_set_style_border_color(outer, lv_color_hex(pal.border_card), 0);
        lv_obj_set_style_border_opa(outer, LV_OPA_COVER, 0);
        lv_obj_align(outer, LV_ALIGN_TOP_LEFT, 10, 12);
        lv_obj_t* inner = MakeRect(outer, 14, 14, lv_color_hex(pal.accent), LV_RADIUS_CIRCLE);
        lv_obj_set_style_border_width(inner, 2, 0);
        lv_obj_set_style_border_color(inner, ui_theme::TextInverse(), 0);
        lv_obj_set_style_border_opa(inner, LV_OPA_COVER, 0);
        lv_obj_center(inner);

        lv_obj_t* name =
            MakeText(opt, pal.name, lv_color_hex(pal.text_primary), TextSize::kSmall, false);
        lv_obj_align(name, LV_ALIGN_TOP_LEFT, 48, 16);

        lv_obj_t* desc = MakeText(opt, pal.short_desc, lv_color_hex(pal.text_secondary),
                                  TextSize::kSmall, false);
        lv_obj_set_width(desc, opt_w - 20);
        lv_label_set_long_mode(desc, LV_LABEL_LONG_DOT);
        lv_obj_align(desc, LV_ALIGN_BOTTOM_LEFT, 10, -10);

        if (selected) {
            lv_obj_t* tag = MakeRect(opt, 38, 18, lv_color_hex(pal.accent), ui_theme::kRadiusPill);
            lv_obj_align(tag, LV_ALIGN_TOP_RIGHT, -8, 8);
            lv_obj_t* tl = MakeText(tag, "当前", ui_theme::TextInverse(), TextSize::kSmall, true);
            lv_obj_center(tl);
        }
    }

    lv_obj_t* th_close =
        MakeGhostButton(tcard, 384, 40, "关闭", OnThemeModalClose, nullptr, ui_theme::kRadiusInset);
    lv_obj_set_pos(th_close, 18, 340);

    lv_obj_add_flag(g_theme_modal, LV_OBJ_FLAG_HIDDEN);

    RefreshSettingsLive();
}

/* ================= 全局响铃提醒弹层（闹钟 / 计时器到期时跨页置顶提示） ================= */
lv_obj_t* g_ring_modal = nullptr;
lv_obj_t* g_ring_title = nullptr;
lv_obj_t* g_ring_detail = nullptr;
lv_obj_t* g_ring_primary_label = nullptr;
lv_obj_t* g_ring_secondary_label = nullptr;
bool g_ring_is_alarm = false;

void OnRingDismiss(lv_event_t*) {
    if (g_ring_is_alarm) {
        AlarmApp::GetInstance().DismissRinging();
    } else {
        TimerApp::GetInstance().AcknowledgeReminder();
        /* 本端已关闭计时器：丢弃挂起的到点语音提醒并断开云端对话，小智不再回应 */
        Application::GetInstance().EndVoiceSession();
    }
    music::MusicApp::Get().EndDuck();
    if (g_ring_modal != nullptr && lv_obj_is_valid(g_ring_modal)) {
        lv_obj_add_flag(g_ring_modal, LV_OBJ_FLAG_HIDDEN);
    }
}

void OnRingSnooze(lv_event_t*) {
    if (g_ring_is_alarm) {
        AlarmApp::GetInstance().SnoozeRinging(5);
    } else {
        TimerApp::GetInstance().Extend(300);
    }
    music::MusicApp::Get().EndDuck();
    if (g_ring_modal != nullptr && lv_obj_is_valid(g_ring_modal)) {
        lv_obj_add_flag(g_ring_modal, LV_OBJ_FLAG_HIDDEN);
    }
}

void EnsureRingModal() {
    if (g_ring_modal != nullptr && lv_obj_is_valid(g_ring_modal)) {
        return;
    }
    lv_obj_t* host = UiManager::GetInstance().OverlayLayer();
    if (host == nullptr) {
        return;
    }
    g_ring_modal = MakeRect(host, 480, 480, ui_theme::ModalScrim(), 0, 130);
    lv_obj_set_pos(g_ring_modal, 0, 0);
    EnableClick(g_ring_modal, nullptr);

    lv_obj_t* card = MakeCard(g_ring_modal, 396, 250, ui_theme::kRadiusHero);
    lv_obj_center(card);
    lv_obj_set_style_border_width(card, 2, 0);
    lv_obj_set_style_border_color(card, ui_theme::AccentApricot(), 0);

    lv_obj_t* icon_bg = MakeRect(card, 56, 56, ui_theme::AccentApricotSoft(), LV_RADIUS_CIRCLE);
    lv_obj_align(icon_bg, LV_ALIGN_TOP_MID, 0, 18);
    lv_obj_t* ic = MakeIcon(icon_bg, MATERIAL_SYMBOLS_ALARM, ui_theme::AccentApricot());
    lv_obj_center(ic);

    g_ring_title = MakeText(card, "时间到了", ui_theme::TextPrimary(), TextSize::kTitle, true);
    lv_obj_align(g_ring_title, LV_ALIGN_TOP_MID, 0, 82);

    g_ring_detail = MakeText(card, "", ui_theme::TextSecondary(), TextSize::kBody, true);
    lv_obj_set_width(g_ring_detail, 356);
    lv_label_set_long_mode(g_ring_detail, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(g_ring_detail, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(g_ring_detail, LV_ALIGN_TOP_MID, 0, 130);

    lv_obj_t* stop_btn = MakePrimaryButton(card, 174, 48, "关闭提醒", OnRingDismiss, nullptr,
                                           ui_theme::kRadiusInset);
    lv_obj_set_pos(stop_btn, 18, 182);
    g_ring_primary_label = lv_obj_get_child(stop_btn, 0);

    lv_obj_t* snooze_btn =
        MakeGhostButton(card, 174, 48, "5分钟后", OnRingSnooze, nullptr, ui_theme::kRadiusInset);
    lv_obj_set_pos(snooze_btn, 204, 182);
    g_ring_secondary_label = lv_obj_get_child(snooze_btn, 0);

    lv_obj_add_flag(g_ring_modal, LV_OBJ_FLAG_HIDDEN);
}

void SyncRingModal() {
    const bool alarm_ringing = AlarmApp::GetInstance().IsRinging();
    const auto timer = TimerApp::GetInstance().Get();
    const bool timer_ringing = timer.reminding;

    if (!alarm_ringing && !timer_ringing) {
        if (g_ring_modal != nullptr && lv_obj_is_valid(g_ring_modal)) {
            lv_obj_add_flag(g_ring_modal, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }

    EnsureRingModal();
    if (g_ring_modal == nullptr || !lv_obj_is_valid(g_ring_modal)) {
        return;
    }
    const bool was_hidden = lv_obj_has_flag(g_ring_modal, LV_OBJ_FLAG_HIDDEN);
    if (was_hidden) {
        UiManager::GetInstance().NotifyUserActivity();
    }

    if (alarm_ringing) {
        g_ring_is_alarm = true;
        const auto a = AlarmApp::GetInstance().RingingAlarm();
        SetLabelIfChanged(g_ring_title, "闹钟响了");
        SetLabelIfChanged(g_ring_detail, AlarmApp::Format(a).c_str());
        SetLabelIfChanged(g_ring_primary_label, "关闭闹钟");
        SetLabelIfChanged(g_ring_secondary_label, "贪睡 5 分");
    } else {
        g_ring_is_alarm = false;
        const int overdue_min = std::max(0, timer.reminder_count - 1);
        SetLabelIfChanged(g_ring_title, overdue_min > 0 ? "计时器已超时" : "计时器已结束");
        std::string detail = timer.task_name.empty() ? "倒计时" : timer.task_name;
        if (overdue_min > 0) {
            detail += " · 已超时 " + std::to_string(overdue_min) + " 分钟";
        } else {
            detail += " · 要关闭或延长时间吗？";
        }
        SetLabelIfChanged(g_ring_detail, detail.c_str());
        SetLabelIfChanged(g_ring_primary_label, "关闭计时器");
        SetLabelIfChanged(g_ring_secondary_label, "延长 5 分");
    }
    lv_obj_remove_flag(g_ring_modal, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(g_ring_modal);
}

/* ================= 灵感盲盒页面（图片优先 · 极简文字 · 语音陪玩 · 游戏化 4 阶段）
 * ================= */
enum class IdeaView { kRecommend, kChallenge, kPlay, kCelebrate };

IdeaView g_idea_view = IdeaView::kRecommend;
lv_obj_t* g_idea_stage_root = nullptr;
lv_obj_t* g_idea_filter_modal = nullptr;
lv_obj_t* g_idea_done_modal = nullptr;
lv_obj_t* g_idea_done_msg = nullptr;
lv_obj_t* g_idea_done_list = nullptr;
lv_obj_t* g_idea_dur_btns[5] = {};
lv_obj_t* g_idea_scene_btns[3] = {};
lv_obj_t* g_idea_players_btns[3] = {};
lv_obj_t* g_idea_style_btns[5] = {};
ideabox::Filter g_idea_edit_filter{};
unsigned g_idea_seen_rev = 0xFFFFFFFFu;
std::string g_idea_toast_text;
std::string g_idea_celebrate_praise;

/* 陪玩阶段实时语音状态 & 轻量动画控件（页面隐藏或切换阶段时自动暂停） */
constexpr int kIdeaWaveBars = 9;
constexpr int kIdeaSparkles = 6;
lv_obj_t* g_idea_play_waves[kIdeaWaveBars] = {};
lv_obj_t* g_idea_play_state_pill = nullptr;
lv_obj_t* g_idea_play_state_lbl = nullptr;
lv_obj_t* g_idea_play_hint_lbl = nullptr;
lv_obj_t* g_idea_play_prompt_lbl = nullptr;
lv_obj_t* g_idea_play_mic_lbl = nullptr;
lv_obj_t* g_idea_sparkles[kIdeaSparkles] = {};
lv_timer_t* g_idea_anim_timer = nullptr;
lv_timer_t* g_idea_voice_timer = nullptr;
std::string g_idea_pending_voice;
bool g_idea_pending_only_if_idle = false;
bool g_idea_render_pending = false;
bool g_in_theme_rebuild = false;
uint32_t g_idea_anim_phase = 0;
unsigned g_idea_ai_entry_rev = 0;
unsigned g_idea_ai_shown_rev = 0;
bool g_idea_play_started = false;
int g_idea_offline_prompt_idx = 0;

void ResetIdeaStageRefs() {
    for (int i = 0; i < kIdeaWaveBars; ++i) {
        g_idea_play_waves[i] = nullptr;
    }
    for (int i = 0; i < kIdeaSparkles; ++i) {
        g_idea_sparkles[i] = nullptr;
    }
    g_idea_play_state_pill = nullptr;
    g_idea_play_state_lbl = nullptr;
    g_idea_play_hint_lbl = nullptr;
    g_idea_play_prompt_lbl = nullptr;
    g_idea_play_mic_lbl = nullptr;
}

void UpdateIdeaAnimTimerState() {
    if (g_idea_anim_timer == nullptr) {
        return;
    }
    const UiManager& ui = UiManager::GetInstance();
    const bool active = ui.IsPageVisible() && ui.CurrentPageId() == "ideabox" &&
                        (g_idea_view == IdeaView::kPlay || g_idea_view == IdeaView::kCelebrate);
    if (active) {
        lv_timer_resume(g_idea_anim_timer);
    } else {
        lv_timer_pause(g_idea_anim_timer);
    }
}

void IdeaAnimTimerCb(lv_timer_t*) {
    ++g_idea_anim_phase;
    if (g_idea_view == IdeaView::kPlay) {
        static const int kWaveH[8][kIdeaWaveBars] = {
            {10, 18, 28, 20, 32, 22, 26, 16, 10}, {14, 24, 20, 30, 18, 28, 16, 22, 12},
            {18, 14, 30, 16, 26, 14, 30, 18, 14}, {12, 26, 16, 24, 34, 20, 22, 14, 16},
            {16, 20, 26, 32, 20, 30, 18, 24, 12}, {10, 28, 18, 22, 28, 16, 28, 20, 10},
            {14, 16, 32, 24, 18, 26, 20, 14, 16}, {12, 22, 24, 18, 30, 24, 16, 26, 12},
        };
        const int row = static_cast<int>(g_idea_anim_phase % 8);
        for (int i = 0; i < kIdeaWaveBars; ++i) {
            if (g_idea_play_waves[i] != nullptr && lv_obj_is_valid(g_idea_play_waves[i])) {
                lv_obj_set_height(g_idea_play_waves[i], kWaveH[row][i]);
            }
        }
    } else if (g_idea_view == IdeaView::kCelebrate) {
        for (int i = 0; i < kIdeaSparkles; ++i) {
            if (g_idea_sparkles[i] != nullptr && lv_obj_is_valid(g_idea_sparkles[i])) {
                const bool bright = ((g_idea_anim_phase + static_cast<uint32_t>(i)) % 2) == 0;
                lv_obj_set_style_bg_opa(g_idea_sparkles[i], bright ? LV_OPA_COVER : LV_OPA_50, 0);
            }
        }
    }
}

/* 离线/初始互动开场题（简短有趣，让孩子一眼看懂，不出现长篇文字墙） */
const char* IdeaPlayStarterPrompt(const ideabox::Activity& act, int offset) {
    static const char* kOfflineFun[] = {
        "耳朵长长尾巴短，爱吃萝卜蹦蹦跳，猜猜我是谁？",
        "什么东西越洗越脏？想一想大声说出来吧！",
        "故事接龙：一只背着彩虹书包的小恐龙走进了森林…接下来发生了什么？",
        "知识小问答：长颈鹿的舌头是什么颜色的？猜猜看！",
        "记忆挑战：记住这三个词——草莓、火箭、小熊！倒着说一遍吧！",
        "什么门永远关不上？哈哈，小朋友你猜到了吗？",
    };
    if (offset > 0) {
        constexpr int kCount = static_cast<int>(sizeof(kOfflineFun) / sizeof(kOfflineFun[0]));
        return kOfflineFun[(offset - 1) % kCount];
    }
    switch (act.category) {
        case ideabox::Category::kRiddle:
            return "小智已经准备好谜语啦！直接说话或点下方「点我说话」开始猜吧！";
        case ideabox::Category::kStory:
            return "我们来玩故事接龙！你先说第一句，或点下方让小智开个头吧！";
        case ideabox::Category::kMemory:
            return "小侦探准备好了吗？点下方让小智出记忆小挑战，一起比比眼力！";
        case ideabox::Category::kSport:
            return "动起来啦！点下方让小智喊口令，跟着小智一起做动作！";
        case ideabox::Category::kCraft:
            return "边做边聊更好玩！点下方让小智给你出创意灵感和夸夸！";
        default:
            return "小智陪你一起玩！直接说出你的想法，或点下方「点我说话」开始！";
    }
}

const char* IdeaPlayModeTag(const ideabox::Activity& act) {
    switch (act.category) {
        case ideabox::Category::kRiddle:
            return "猜谜 · 脑筋急转弯";
        case ideabox::Category::kStory:
            return "故事接龙 · 问答";
        case ideabox::Category::kMemory:
            return "记忆 · 观察挑战";
        case ideabox::Category::kSport:
            return "口令 · 互动游戏";
        case ideabox::Category::kCraft:
            return "创意 · 陪玩搭档";
        case ideabox::Category::kParentChild:
            return "亲子 · 互动游戏";
        default:
            return "小智 · 互动游戏";
    }
}

void StyleFilterChip(lv_obj_t* btn, bool active) {
    if (btn == nullptr || !lv_obj_is_valid(btn)) {
        return;
    }
    lv_obj_set_style_bg_color(btn, active ? ui_theme::AccentSoft() : ui_theme::BgCardInset(), 0);
    lv_obj_set_style_border_color(btn, active ? ui_theme::Accent() : ui_theme::BorderCard(), 0);
    lv_obj_t* lbl = lv_obj_get_child(btn, 0);
    if (lbl != nullptr && lv_obj_is_valid(lbl)) {
        lv_obj_set_style_text_color(lbl, active ? ui_theme::Accent() : ui_theme::TextPrimary(), 0);
    }
}

void SyncIdeaFilterModalVisuals() {
    static const int kDurs[5] = {0, 5, 10, 15, 30};
    for (int i = 0; i < 5; ++i) {
        StyleFilterChip(g_idea_dur_btns[i], g_idea_edit_filter.duration_min == kDurs[i]);
    }
    for (int i = 0; i < 3; ++i) {
        StyleFilterChip(g_idea_scene_btns[i], static_cast<int>(g_idea_edit_filter.scene) == i);
        StyleFilterChip(g_idea_players_btns[i], static_cast<int>(g_idea_edit_filter.players) == i);
    }
    for (int i = 0; i < 5; ++i) {
        StyleFilterChip(g_idea_style_btns[i], static_cast<int>(g_idea_edit_filter.style) == i);
    }
}

void CloseIdeaModals() {
    if (g_idea_filter_modal != nullptr && lv_obj_is_valid(g_idea_filter_modal)) {
        lv_obj_add_flag(g_idea_filter_modal, LV_OBJ_FLAG_HIDDEN);
    }
    if (g_idea_done_modal != nullptr && lv_obj_is_valid(g_idea_done_modal)) {
        lv_obj_add_flag(g_idea_done_modal, LV_OBJ_FLAG_HIDDEN);
    }
}

void OpenIdeaHistoryModal() {
    if (g_idea_done_modal == nullptr || !lv_obj_is_valid(g_idea_done_modal)) {
        return;
    }
    const auto stats = ideabox::IdeaBoxApp::GetInstance().GetStats();
    if (g_idea_done_msg != nullptr && lv_obj_is_valid(g_idea_done_msg)) {
        SetLabelIfChanged(g_idea_done_msg, stats.total_completed > 0
                                               ? "每一次好奇探索都值得为你鼓掌！"
                                               : "还没有完成记录，挑个好玩的活动试试吧！");
    }
    if (g_idea_done_list != nullptr && lv_obj_is_valid(g_idea_done_list)) {
        std::string txt = "今天已完成 " + std::to_string(stats.today_completed) + " 次 · 累计 " +
                          std::to_string(stats.total_completed) + " 次";
        if (!stats.recent.empty()) {
            txt += "\n最近玩过：";
            for (size_t i = 0; i < stats.recent.size() && i < 4; ++i) {
                txt += "\n· " + stats.recent[i].time_str + " " + stats.recent[i].title;
            }
        }
        SetLabelIfChanged(g_idea_done_list, txt.c_str());
    }
    lv_obj_clear_flag(g_idea_done_modal, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(g_idea_done_modal);
}

void IdeaBoxSyncLiveAi(const LiveDeviceInfo& info) {
    if (g_idea_view != IdeaView::kPlay) {
        return;
    }
    const char* st_txt = "待命";
    const char* hint_txt = "直接说话或点下方继续";
    const char* btn_txt = "点我说话 / 下一题";
    lv_color_t pill_bg = ui_theme::AccentSoft();
    lv_color_t pill_bd = ui_theme::AccentBorder();
    lv_color_t pill_fg = ui_theme::Accent();

    if (info.listening) {
        st_txt = "聆听中";
        hint_txt = "我在认真听你说…";
        btn_txt = "正在听你说…";
        pill_bg = ui_theme::AccentApricotSoft();
        pill_bd = ui_theme::AccentApricotBorder();
        pill_fg = ui_theme::Danger();
    } else if (std::strcmp(info.state_text, "回复中") == 0) {
        st_txt = "回答中";
        hint_txt = "小智正在出题/回应…";
        btn_txt = "点我打断并回答";
        pill_bg = ui_theme::TileMistBg();
        pill_bd = ui_theme::BorderCard();
        pill_fg = ui_theme::TileMistFg();
    } else if (!info.wifi_connected) {
        st_txt = "离线";
        hint_txt = "离线也可点下方换趣味题";
        btn_txt = "换一道离线趣味题";
        pill_bg = ui_theme::BgCardInset();
        pill_bd = ui_theme::BorderDashed();
        pill_fg = ui_theme::TextSecondary();
    }

    if (g_idea_play_state_pill != nullptr && lv_obj_is_valid(g_idea_play_state_pill)) {
        ui_theme::ApplyPaperStamp(g_idea_play_state_pill, pill_bg, pill_bd);
    }
    if (g_idea_play_state_lbl != nullptr && lv_obj_is_valid(g_idea_play_state_lbl)) {
        SetLabelIfChanged(g_idea_play_state_lbl, st_txt);
        lv_obj_set_style_text_color(g_idea_play_state_lbl, pill_fg, 0);
    }
    if (g_idea_play_hint_lbl != nullptr && lv_obj_is_valid(g_idea_play_hint_lbl)) {
        SetLabelIfChanged(g_idea_play_hint_lbl, hint_txt);
    }
    if (g_idea_play_mic_lbl != nullptr && lv_obj_is_valid(g_idea_play_mic_lbl)) {
        SetLabelIfChanged(g_idea_play_mic_lbl, btn_txt);
    }

    /* 仅展示小智最新一句问题/提示（绝不堆叠聊天长文） */
    std::string latest;
    unsigned rev = 0;
    {
        std::lock_guard<std::mutex> lock(g_ai_chat_mutex);
        rev = g_idea_ai_latest_rev;
        if (rev > g_idea_ai_entry_rev && rev != g_idea_ai_shown_rev) {
            latest = g_idea_ai_latest_line;
        }
    }
    if (!latest.empty() && g_idea_play_prompt_lbl != nullptr &&
        lv_obj_is_valid(g_idea_play_prompt_lbl)) {
        g_idea_ai_shown_rev = rev;
        SetLabelIfChanged(g_idea_play_prompt_lbl, latest.c_str());
    }
}

/* ---------------- 灵感盲盒自然语音互动调度（防抖 + 退出立即断开） ---------------- */
void CancelIdeaVoice(bool disconnect_session) {
    g_idea_pending_voice.clear();
    g_idea_pending_only_if_idle = false;
    if (g_idea_voice_timer != nullptr) {
        lv_timer_delete(g_idea_voice_timer);
        g_idea_voice_timer = nullptr;
    }
    if (disconnect_session) {
        g_idea_play_started = false;
#ifdef ESP_PLATFORM
        Application::GetInstance().EndVoiceSession();
#endif
    }
}

void IdeaVoiceTimerCb(lv_timer_t* timer) {
    lv_timer_delete(timer);
    g_idea_voice_timer = nullptr;
    const std::string trigger = g_idea_pending_voice;
    const bool only_if_idle = g_idea_pending_only_if_idle;
    g_idea_pending_voice.clear();
    g_idea_pending_only_if_idle = false;

    if (trigger.empty()) {
        return;
    }
    const UiManager& ui = UiManager::GetInstance();
    if (!ui.IsPageVisible() || ui.CurrentPageId() != "ideabox") {
        return;
    }
#ifdef ESP_PLATFORM
    if (!WifiManager::GetInstance().IsConnected()) {
        return;
    }
    auto& app = Application::GetInstance();
    if (only_if_idle && app.GetDeviceState() != kDeviceStateIdle) {
        /* 已在语音对话中（如通过语音打开盲盒），避免打断小智当前回复 */
        return;
    }
    if (g_idea_view == IdeaView::kPlay) {
        g_idea_play_started = true;
    }
    app.PromptVoice(trigger, true);
#else
    (void)only_if_idle;
    if (XzClient::Get().IsConnected()) {
        const auto& act = ideabox::IdeaBoxApp::GetInstance().Current();
        if (g_idea_view == IdeaView::kPlay) {
            g_idea_play_started = true;
        }
        XzClient::Get().SendText(trigger + "（「" + std::string(act.title) + "」）");
    }
#endif
}

void ScheduleIdeaVoice(const char* trigger, uint32_t delay_ms, bool only_if_idle = false) {
    CancelIdeaVoice(false);
    if (trigger == nullptr || trigger[0] == '\0') {
        return;
    }
    g_idea_pending_voice = trigger;
    g_idea_pending_only_if_idle = only_if_idle;
    g_idea_voice_timer = lv_timer_create(IdeaVoiceTimerCb, delay_ms, nullptr);
}

void AsyncIdeaBoxRender(void*) {
    g_idea_render_pending = false;
    IdeaBoxRender();
}

/* 严禁在子按钮点击回调里同步 lv_obj_clean 删除触发事件的对象自身（LVGL 9 UAF 风险）；
 * 统一收口到合并异步重绘，快速连点也仅触发 1 次安全重建。 */
void ScheduleIdeaBoxRender() {
    if (g_idea_render_pending) {
        return;
    }
    g_idea_render_pending = true;
    lv_async_call(AsyncIdeaBoxRender, nullptr);
}

/* ---------------- 灵感盲盒交互事件 ---------------- */
void OnIdeaBackToRecommend(lv_event_t*) {
    CancelIdeaVoice(true);
    ideabox::IdeaBoxApp::GetInstance().ExitChallenge();
    g_idea_view = IdeaView::kRecommend;
    g_idea_toast_text.clear();
    ScheduleIdeaBoxRender();
}

void OnIdeaStartChallenge(lv_event_t*) {
    g_idea_toast_text.clear();
    ideabox::IdeaBoxApp::GetInstance().StartChallenge();
    g_idea_view = IdeaView::kChallenge;
    ScheduleIdeaBoxRender();
    ScheduleIdeaVoice("讲解当前步骤", 240);
}

void OnIdeaReplaySame(lv_event_t*) {
    g_idea_toast_text.clear();
    ideabox::IdeaBoxApp::GetInstance().StartChallenge();
    g_idea_view = IdeaView::kChallenge;
    ScheduleIdeaBoxRender();
    ScheduleIdeaVoice("讲解当前步骤", 240);
}

void OnIdeaNext(lv_event_t*) {
    bool fell_back = false;
    ideabox::IdeaBoxApp::GetInstance().RecommendNext(&fell_back);
    g_idea_view = IdeaView::kRecommend;
    g_idea_toast_text = fell_back ? "条件放宽，换了个新灵感！" : "";
    ScheduleIdeaBoxRender();
    ScheduleIdeaVoice("介绍灵感盲盒", 420);
}

void OnIdeaStepPrev(lv_event_t*) {
    auto& box = ideabox::IdeaBoxApp::GetInstance();
    if (box.ChallengeStep() <= 0) {
        return;
    }
    box.PrevStep();
    ScheduleIdeaBoxRender();
    ScheduleIdeaVoice("讲解当前步骤", 260);
}

void OnIdeaStepNext(lv_event_t*) {
    auto& box = ideabox::IdeaBoxApp::GetInstance();
    const auto& act = box.Current();
    if (box.ChallengeStep() + 1 >= act.step_count) {
        g_idea_celebrate_praise = box.MarkCurrentCompleted();
        g_idea_view = IdeaView::kCelebrate;
        g_idea_toast_text.clear();
        ScheduleIdeaBoxRender();
        ScheduleIdeaVoice("挑战完成了", 240);
        return;
    }
    box.NextStep();
    ScheduleIdeaBoxRender();
    ScheduleIdeaVoice("讲解当前步骤", 260);
}

void OnIdeaStepExplain(lv_event_t*) {
#ifdef ESP_PLATFORM
    if (!WifiManager::GetInstance().IsConnected()) {
        g_idea_toast_text = "离线模式：跟着卡片小步骤一步步做就很棒！";
        ScheduleIdeaBoxRender();
        return;
    }
    g_idea_toast_text = "小智正在为你讲解这一步…";
    ScheduleIdeaBoxRender();
    ScheduleIdeaVoice("讲解当前步骤", 50);
#else
    auto& box = ideabox::IdeaBoxApp::GetInstance();
    const auto& act = box.Current();
    const int idx = std::clamp(box.ChallengeStep(), 0, std::max(0, act.step_count - 1));
    if (XzClient::Get().IsConnected()) {
        std::string msg = "用小朋友听得懂的话简短讲解「" + std::string(act.title) + "」第 " +
                          std::to_string(idx + 1) + " 步：" +
                          std::string(act.steps[idx] ? act.steps[idx] : "");
        XzClient::Get().SendText(msg);
        g_idea_toast_text = "小智正在为你讲解这一步…";
    } else {
        g_idea_toast_text = "连网后点击可听小智同步讲解和鼓励哦！";
    }
    ScheduleIdeaBoxRender();
#endif
}

void EnterIdeaPlayMode(bool trigger_voice_now) {
    {
        std::lock_guard<std::mutex> lock(g_ai_chat_mutex);
        g_idea_ai_entry_rev = g_idea_ai_latest_rev;
        g_idea_ai_shown_rev = g_idea_ai_latest_rev;
    }
    g_idea_offline_prompt_idx = 0;
    g_idea_play_started = false;
    ideabox::IdeaBoxApp::GetInstance().EnterPlay();
    g_idea_view = IdeaView::kPlay;
    g_idea_toast_text.clear();
    ScheduleIdeaBoxRender();

    if (!trigger_voice_now) {
        return;
    }
    ScheduleIdeaVoice("小智陪我玩", 180);
}

void OnIdeaPlayWithAi(lv_event_t*) { EnterIdeaPlayMode(true); }

void OnIdeaPlayTalk(lv_event_t*) {
    static uint32_t last_ms = 0;
    const uint32_t now = lv_tick_get();
    if (last_ms != 0 && (now - last_ms) < 350) {
        return;
    }
    last_ms = now;

    const auto& act = ideabox::IdeaBoxApp::GetInstance().Current();
#ifdef ESP_PLATFORM
    if (!WifiManager::GetInstance().IsConnected()) {
        ++g_idea_offline_prompt_idx;
        if (g_idea_play_prompt_lbl != nullptr && lv_obj_is_valid(g_idea_play_prompt_lbl)) {
            SetLabelIfChanged(g_idea_play_prompt_lbl,
                              IdeaPlayStarterPrompt(act, g_idea_offline_prompt_idx));
        }
        return;
    }
    if (!g_idea_play_started) {
        ScheduleIdeaVoice("小智陪我玩", 50);
    } else {
        Application::GetInstance().ToggleChatState();
    }
#else
    if (XzClient::Get().IsConnected()) {
        XzClient::Get().SendText(g_idea_play_started ? "请继续下一题，简短一点适合小朋友！"
                                                     : ("小智陪我玩「" + std::string(act.title) +
                                                        "」：" + std::string(act.ai_play_guide)));
        g_idea_play_started = true;
    } else {
        ++g_idea_offline_prompt_idx;
        if (g_idea_play_prompt_lbl != nullptr && lv_obj_is_valid(g_idea_play_prompt_lbl)) {
            SetLabelIfChanged(g_idea_play_prompt_lbl,
                              IdeaPlayStarterPrompt(act, g_idea_offline_prompt_idx));
        }
    }
#endif
}

void OnIdeaPlaySwitchGame(lv_event_t*) {
    ideabox::IdeaBoxApp::GetInstance().RecommendNext(nullptr);
    EnterIdeaPlayMode(true);
}

void OnIdeaMarkDone(lv_event_t*) {
    g_idea_celebrate_praise = ideabox::IdeaBoxApp::GetInstance().MarkCurrentCompleted();
    g_idea_view = IdeaView::kCelebrate;
    g_idea_toast_text.clear();
    ScheduleIdeaBoxRender();
    ScheduleIdeaVoice("挑战完成了", 220);
}

void OnIdeaOpenFilter(lv_event_t*) {
    if (g_idea_filter_modal == nullptr || !lv_obj_is_valid(g_idea_filter_modal)) {
        return;
    }
    g_idea_edit_filter = ideabox::IdeaBoxApp::GetInstance().GetFilter();
    SyncIdeaFilterModalVisuals();
    lv_obj_clear_flag(g_idea_filter_modal, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(g_idea_filter_modal);
}

void OnIdeaOpenStats(lv_event_t*) { OpenIdeaHistoryModal(); }

void OnIdeaFilterDur(lv_event_t* e) {
    g_idea_edit_filter.duration_min =
        static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    SyncIdeaFilterModalVisuals();
}

void OnIdeaFilterScene(lv_event_t* e) {
    g_idea_edit_filter.scene =
        static_cast<ideabox::Scene>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    SyncIdeaFilterModalVisuals();
}

void OnIdeaFilterPlayers(lv_event_t* e) {
    g_idea_edit_filter.players =
        static_cast<ideabox::Players>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    SyncIdeaFilterModalVisuals();
}

void OnIdeaFilterStyle(lv_event_t* e) {
    g_idea_edit_filter.style =
        static_cast<ideabox::Style>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    SyncIdeaFilterModalVisuals();
}

void OnIdeaFilterReset(lv_event_t*) {
    g_idea_edit_filter = ideabox::Filter{};
    SyncIdeaFilterModalVisuals();
}

void OnIdeaFilterApply(lv_event_t*) {
    g_idea_toast_text.clear();
    ideabox::IdeaBoxApp::GetInstance().SetFilter(g_idea_edit_filter);
    g_idea_view = IdeaView::kRecommend;
    CloseIdeaModals();
    IdeaBoxRender();
    ScheduleIdeaVoice("介绍灵感盲盒", 380);
}

void OnIdeaModalClose(lv_event_t*) { CloseIdeaModals(); }

/* 在圆角裁切容器内居中渲染离线 3D 绘本插图（scale=256 为原尺寸 224×126） */
lv_obj_t* CreateIdeaArtBanner(lv_obj_t* parent, int x, int y, int w, int h, int radius,
                              ideabox_art::ArtId art_id, uint16_t scale) {
    lv_obj_t* frame = MakeRect(parent, w, h, ui_theme::BgCardInset(), radius);
    lv_obj_set_pos(frame, x, y);
    lv_obj_set_style_clip_corner(frame, true, 0);
    lv_obj_clear_flag(frame, LV_OBJ_FLAG_SCROLLABLE);

    const lv_image_dsc_t* dsc = ideabox_art::GetImage(art_id);
    if (dsc != nullptr) {
        lv_obj_t* img = lv_image_create(frame);
        lv_image_set_src(img, dsc);
        lv_image_set_scale(img, scale);
        lv_image_set_antialias(img, true);
        lv_obj_center(img);
    }
    return frame;
}

void IdeaBoxRender() {
    auto& box = ideabox::IdeaBoxApp::GetInstance();
    box.Initialize();
    g_idea_seen_rev = box.Revision();

    /* 与 IdeaBoxApp 保持阶段同步（支持语音 MCP 说「开始挑战/下一步/陪我玩/完成了」实时翻页） */
    switch (box.CurrentStage()) {
        case ideabox::Stage::kChallenge:
            g_idea_view = IdeaView::kChallenge;
            break;
        case ideabox::Stage::kPlay:
            g_idea_view = IdeaView::kPlay;
            break;
        case ideabox::Stage::kCelebrate:
            g_idea_view = IdeaView::kCelebrate;
            if (g_idea_celebrate_praise.empty()) {
                g_idea_celebrate_praise = box.LastPraise();
            }
            break;
        case ideabox::Stage::kRecommend:
        default:
            g_idea_view = IdeaView::kRecommend;
            break;
    }

    if (g_idea_stage_root == nullptr || !lv_obj_is_valid(g_idea_stage_root)) {
        return;
    }
    ResetIdeaStageRefs();
    lv_obj_clean(g_idea_stage_root);

    const auto& act = box.Current();
    const auto stats = box.GetStats();
    const auto art_id =
        static_cast<ideabox_art::ArtId>(ideabox::IdeaBoxApp::ArtIdForActivity(act.id));

    constexpr int kCardX = ui_theme::kPagePadX;             /* 18 */
    constexpr int kCardW = ui_theme::kScreenW - kCardX * 2; /* 444 */
    const bool is_dark = ui_theme::IsDark();
    const lv_color_t badge_bg = is_dark ? lv_color_hex(0x161618) : lv_color_hex(0xFFFFFF);
    const lv_color_t badge_fg = is_dark ? lv_color_hex(0xFFFFFF) : ui_theme::TextPrimary();

    /* ==================== 阶段 0：推荐首页（图片主体 + 大标题 + 一句描述 + 3 大按钮）
     * ==================== */
    if (g_idea_view == IdeaView::kRecommend) {
        lv_obj_t* back = MakeBackButton(g_idea_stage_root, OnBack);
        lv_obj_set_pos(back, kCardX, 46);
        lv_obj_t* htitle =
            MakeHeaderTitle(g_idea_stage_root, "灵感盲盒", ui_theme::TextStatusBar());
        lv_obj_align(htitle, LV_ALIGN_TOP_MID, 0, kHeaderTitleY);

        /* 右上角轻量筛选按钮（不强迫填写，有筛选条件时高亮提示） */
        const auto f = box.GetFilter();
        const bool has_filter = f.duration_min > 0 || f.scene != ideabox::Scene::kAny ||
                                f.players != ideabox::Players::kAny ||
                                f.style != ideabox::Style::kAny;
        lv_obj_t* fbtn = MakeRect(
            g_idea_stage_root, 72, 32, has_filter ? ui_theme::Accent() : ui_theme::HeaderChipBg(),
            ui_theme::kRadiusPill,
            has_filter ? static_cast<lv_opa_t>(LV_OPA_COVER) : ui_theme::kHeaderChipOpa);
        lv_obj_set_style_border_width(fbtn, ui_theme::kBorderW, 0);
        lv_obj_set_style_border_color(fbtn,
                                      has_filter ? ui_theme::Accent() : ui_theme::BorderCard(), 0);
        lv_obj_set_style_border_opa(fbtn, LV_OPA_COVER, 0);
        lv_obj_set_pos(fbtn, ui_theme::kScreenW - kCardX - 72, 48);
        EnableClick(fbtn, OnIdeaOpenFilter, nullptr);
        lv_obj_t* fl = MakeText(fbtn, has_filter ? "已筛选" : "筛选",
                                has_filter ? ui_theme::TextInverse() : ui_theme::TextPrimary(),
                                TextSize::kSmall, true);
        lv_obj_center(fl);

        /* 主视觉卡片（y=88..364, 444×276）：大图为主角 + 极简文字 */
        lv_obj_t* hero = MakeCard(g_idea_stage_root, kCardW, 276, ui_theme::kRadiusHero);
        lv_obj_set_pos(hero, kCardX, 88);

        /* 色彩鲜明的离线 3D 绘本主插图（428×172，微裁边缘保持饱满画幅） */
        lv_obj_t* art = CreateIdeaArtBanner(hero, 8, 8, 428, 172, 15, art_id, 490);

        /* 左上角简短标签胶囊（类型 · 时长 · 室内/户外） */
        char tag_buf[64];
        std::snprintf(tag_buf, sizeof(tag_buf), "%s · %d分钟 · %s",
                      ideabox::IdeaBoxApp::StyleName(act.style), act.duration_min,
                      ideabox::IdeaBoxApp::SceneName(act.scene));
        lv_obj_t* tag_pill = MakeRect(art, LV_SIZE_CONTENT, 24, badge_bg, LV_RADIUS_CIRCLE, 232);
        lv_obj_set_style_pad_hor(tag_pill, 10, 0);
        lv_obj_set_pos(tag_pill, 10, 10);
        lv_obj_t* tag_lbl = MakeText(tag_pill, tag_buf, badge_fg, TextSize::kSmall, true);
        lv_obj_center(tag_lbl);

        /* 右上角仅在需要家长参与时标注安全徽章；不在图片上叠放「已完成」字样 */
        if (act.needs_parent) {
            lv_obj_t* pb = MakeRect(art, LV_SIZE_CONTENT, 24, ui_theme::AccentApricot(),
                                    LV_RADIUS_CIRCLE, 238);
            lv_obj_set_style_pad_hor(pb, 10, 0);
            lv_obj_align(pb, LV_ALIGN_TOP_RIGHT, -10, 10);
            lv_obj_t* pl =
                MakeText(pb, "需家长陪伴", ui_theme::TextInverse(), TextSize::kSmall, true);
            lv_obj_center(pl);
        }

        if (!g_idea_toast_text.empty()) {
            lv_obj_t* tb = MakeRect(art, LV_SIZE_CONTENT, 22, badge_bg, LV_RADIUS_CIRCLE, 232);
            lv_obj_set_style_pad_hor(tb, 10, 0);
            lv_obj_align(tb, LV_ALIGN_BOTTOM_LEFT, 10, -8);
            lv_obj_t* tl =
                MakeText(tb, g_idea_toast_text.c_str(), ui_theme::Accent(), TextSize::kSmall, true);
            lv_obj_center(tl);
        }

        /* 醒目大标题 + 一句有趣的挑战描述（绝不堆材料表和步骤墙） */
        lv_obj_t* title =
            MakeText(hero, act.title, ui_theme::TextPrimary(), TextSize::kTitle, false);
        lv_obj_set_width(title, 412);
        lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
        lv_obj_set_pos(title, 16, 186);

        lv_obj_t* hook =
            MakeText(hero, act.summary, ui_theme::TextSecondary(), TextSize::kBody, false);
        lv_obj_set_width(hook, 412);
        lv_label_set_long_mode(hook, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_line_space(hook, 3, 0);
        lv_obj_set_pos(hook, 16, 224);

        /* 底部 3 个大按钮（开始挑战主按钮 + 换一个 + 陪我玩） */
        lv_obj_t* b_start = MakePrimaryButton(g_idea_stage_root, 432, 44, "开始挑战",
                                              OnIdeaStartChallenge, nullptr, ui_theme::kRadiusPill);
        lv_obj_set_pos(b_start, 24, 372);

        lv_obj_t* b_next = MakeGhostButton(g_idea_stage_root, 202, 40, "换一个", OnIdeaNext,
                                           nullptr, ui_theme::kRadiusPill);
        lv_obj_set_pos(b_next, 32, 422);

        lv_obj_t* b_play =
            MakeRect(g_idea_stage_root, 202, 40, ui_theme::AccentSoft(), ui_theme::kRadiusPill);
        lv_obj_set_style_border_width(b_play, ui_theme::kBorderW, 0);
        lv_obj_set_style_border_color(b_play, ui_theme::AccentBorder(), 0);
        lv_obj_set_style_border_opa(b_play, LV_OPA_COVER, 0);
        lv_obj_set_pos(b_play, 246, 422);
        EnableClick(b_play, OnIdeaPlayWithAi, nullptr);
        lv_obj_t* pl = MakeText(b_play, "陪我玩", ui_theme::Accent(), TextSize::kBody, true);
        lv_obj_center(pl);

        UpdateIdeaAnimTimerState();
        return;
    }

    /* ==================== 阶段 1：开始挑战（一次只展示 1 步 + 简明材料与安全提示 + 语音讲解）
     * ==================== */
    if (g_idea_view == IdeaView::kChallenge) {
        const int step_idx = std::clamp(box.ChallengeStep(), 0, std::max(0, act.step_count - 1));
        const bool is_first = (step_idx == 0);
        const bool is_last = (step_idx + 1 >= act.step_count);

        lv_obj_t* back = MakeBackButton(g_idea_stage_root, OnIdeaBackToRecommend);
        lv_obj_set_pos(back, kCardX, 46);
        lv_obj_t* htitle =
            MakeHeaderTitle(g_idea_stage_root, act.title, ui_theme::TextStatusBar());
        lv_obj_set_width(htitle, 232);
        lv_label_set_long_mode(htitle, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_align(htitle, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(htitle, LV_ALIGN_TOP_MID, 0, kHeaderTitleY);

        char sbuf[24];
        std::snprintf(sbuf, sizeof(sbuf), "%d / %d 步", step_idx + 1, act.step_count);
        lv_obj_t* sbadge =
            MakeRect(g_idea_stage_root, 76, 30, ui_theme::AccentSoft(), LV_RADIUS_CIRCLE);
        ui_theme::ApplyPaperStamp(sbadge, ui_theme::AccentSoft(), ui_theme::AccentBorder());
        lv_obj_set_pos(sbadge, ui_theme::kScreenW - kCardX - 76, 49);
        lv_obj_t* sbl = MakeText(sbadge, sbuf, ui_theme::Accent(), TextSize::kSmall, true);
        lv_obj_center(sbl);

        /* 顶部步骤进度条 */
        lv_obj_t* track = MakeRect(g_idea_stage_root, 432, 6, ui_theme::BgCardInset(), 3);
        lv_obj_set_pos(track, 24, 88);
        const int fill_w = (act.step_count > 0) ? (432 * (step_idx + 1) / act.step_count) : 432;
        lv_obj_t* fill = MakeRect(track, std::max(18, fill_w), 6, ui_theme::Accent(), 3);
        lv_obj_set_pos(fill, 0, 0);

        /* 挑战主卡片（y=102..364, 444×262） */
        lv_obj_t* card = MakeCard(g_idea_stage_root, kCardW, 262, ui_theme::kRadiusHero);
        lv_obj_set_pos(card, kCardX, 102);

        /* 上半区：左侧无裁切 16:9 绘本插图 + 右侧步骤标签与简明材料 */
        CreateIdeaArtBanner(card, 12, 10, 186, 104, 14, art_id, 214);

        char step_tag[28];
        std::snprintf(step_tag, sizeof(step_tag), "第 %d 步", step_idx + 1);
        lv_obj_t* st_pill = MakeRect(card, 72, 24, ui_theme::Accent(), LV_RADIUS_CIRCLE);
        lv_obj_set_pos(st_pill, 208, 12);
        lv_obj_t* st_pl =
            MakeText(st_pill, step_tag, ui_theme::TextInverse(), TextSize::kSmall, true);
        lv_obj_center(st_pl);

        if (act.needs_parent) {
            lv_obj_t* ptag =
                MakeRect(card, 92, 24, ui_theme::AccentApricotSoft(), LV_RADIUS_CIRCLE);
            ui_theme::ApplyPaperStamp(ptag, ui_theme::AccentApricotSoft(),
                                      ui_theme::AccentApricotBorder());
            lv_obj_set_pos(ptag, 286, 12);
            lv_obj_t* ptl =
                MakeText(ptag, "需家长陪伴", ui_theme::AccentApricot(), TextSize::kSmall, true);
            lv_obj_center(ptl);
        }

        std::string mat_txt = std::string("准备：") + act.materials;
        lv_obj_t* mat_lbl =
            MakeText(card, mat_txt.c_str(), ui_theme::TextSecondary(), TextSize::kSmall, false);
        lv_obj_set_width(mat_lbl, 224);
        lv_label_set_long_mode(mat_lbl, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_line_space(mat_lbl, 3, 0);
        lv_obj_set_pos(mat_lbl, 208, 44);

        /* 中区：当前仅 1 步的操作说明（大字清晰，不铺满全屏） */
        lv_obj_t* step_box =
            MakeRect(card, 420, 92, ui_theme::BgCardInset(), ui_theme::kRadiusInset);
        lv_obj_set_pos(step_box, 12, 122);
        const char* step_text = (step_idx < act.step_count && act.steps[step_idx] != nullptr)
                                    ? act.steps[step_idx]
                                    : "";
        lv_obj_t* sl =
            MakeText(step_box, step_text, ui_theme::TextPrimary(), TextSize::kBody, false);
        lv_obj_set_width(sl, 392);
        lv_label_set_long_mode(sl, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_line_space(sl, 4, 0);
        lv_obj_align(sl, LV_ALIGN_LEFT_MID, 14, 0);

        /* 下区：必要安全提示条（简洁明了，绝不省略安全信息） */
        const bool warn_style = act.needs_parent || !g_idea_toast_text.empty();
        lv_obj_t* safe_box = MakeRect(
            card, 420, 34, warn_style ? ui_theme::AccentApricotSoft() : ui_theme::AccentSoft(), 11);
        lv_obj_set_pos(safe_box, 12, 220);
        std::string safe_txt = !g_idea_toast_text.empty()
                                   ? g_idea_toast_text
                                   : (std::string("安全：") + act.safety_note);
        lv_obj_t* safe_lbl =
            MakeText(safe_box, safe_txt.c_str(),
                     warn_style ? ui_theme::AccentApricot() : ui_theme::TextSecondary(),
                     TextSize::kSmall, false);
        lv_obj_set_width(safe_lbl, 398);
        lv_label_set_long_mode(safe_lbl, LV_LABEL_LONG_DOT);
        lv_obj_align(safe_lbl, LV_ALIGN_LEFT_MID, 12, 0);

        /* 底部大按钮：上一步 / 小智讲解 / 下一步(我完成了) + 陪我玩 / 返回盲盒 */
        lv_obj_t* b_prev = MakeGhostButton(g_idea_stage_root, 136, 44, "上一步", OnIdeaStepPrev,
                                           nullptr, ui_theme::kRadiusPill);
        lv_obj_set_pos(b_prev, 24, 372);
        if (is_first) {
            lv_obj_set_style_opa(b_prev, LV_OPA_50, 0);
        }

        lv_obj_t* b_voice =
            MakeRect(g_idea_stage_root, 144, 44, ui_theme::AccentSoft(), ui_theme::kRadiusPill);
        lv_obj_set_style_border_width(b_voice, ui_theme::kBorderW, 0);
        lv_obj_set_style_border_color(b_voice, ui_theme::AccentBorder(), 0);
        lv_obj_set_style_border_opa(b_voice, LV_OPA_COVER, 0);
        lv_obj_set_pos(b_voice, 168, 372);
        EnableClick(b_voice, OnIdeaStepExplain, nullptr);
        lv_obj_t* vl = MakeText(b_voice, "小智讲解", ui_theme::Accent(), TextSize::kBody, true);
        lv_obj_center(vl);

        lv_obj_t* b_next =
            MakePrimaryButton(g_idea_stage_root, 136, 44, is_last ? "我完成了" : "下一步",
                              OnIdeaStepNext, nullptr, ui_theme::kRadiusPill);
        lv_obj_set_pos(b_next, 320, 372);

        lv_obj_t* b_play = MakeGhostButton(g_idea_stage_root, 198, 38, "小智陪我玩",
                                           OnIdeaPlayWithAi, nullptr, ui_theme::kRadiusPill);
        lv_obj_set_pos(b_play, 36, 424);

        lv_obj_t* b_ret = MakeGhostButton(g_idea_stage_root, 198, 38, "返回盲盒",
                                          OnIdeaBackToRecommend, nullptr, ui_theme::kRadiusPill);
        lv_obj_set_pos(b_ret, 246, 424);

        UpdateIdeaAnimTimerState();
        return;
    }

    /* ==================== 阶段 2：陪我玩（语音为主 + 动画声波 + 仅显示当前一题）
     * ==================== */
    if (g_idea_view == IdeaView::kPlay) {
        lv_obj_t* back = MakeBackButton(g_idea_stage_root, OnIdeaBackToRecommend);
        lv_obj_set_pos(back, kCardX, 46);
        lv_obj_t* htitle =
            MakeHeaderTitle(g_idea_stage_root, "小智陪我玩", ui_theme::TextStatusBar());
        lv_obj_align(htitle, LV_ALIGN_TOP_MID, 0, kHeaderTitleY);

        g_idea_play_state_pill =
            MakeRect(g_idea_stage_root, 74, 30, ui_theme::AccentSoft(), LV_RADIUS_CIRCLE);
        ui_theme::ApplyPaperStamp(g_idea_play_state_pill, ui_theme::AccentSoft(),
                                  ui_theme::AccentBorder());
        lv_obj_set_pos(g_idea_play_state_pill, ui_theme::kScreenW - kCardX - 74, 49);
        g_idea_play_state_lbl =
            MakeText(g_idea_play_state_pill, "待命", ui_theme::Accent(), TextSize::kSmall, true);
        lv_obj_center(g_idea_play_state_lbl);

        /* 陪玩主卡片（y=88..364, 444×276） */
        lv_obj_t* card = MakeCard(g_idea_stage_root, kCardW, 276, ui_theme::kRadiusHero);
        lv_obj_set_pos(card, kCardX, 88);

        /* 上区：左 3D 绘本插图 + 右互动主题与轻量声波动画 */
        CreateIdeaArtBanner(card, 12, 12, 186, 104, 14, art_id, 214);

        lv_obj_t* mtag =
            MakeRect(card, LV_SIZE_CONTENT, 24, ui_theme::AccentSoft(), LV_RADIUS_CIRCLE);
        lv_obj_set_style_pad_hor(mtag, 10, 0);
        lv_obj_set_pos(mtag, 210, 12);
        lv_obj_t* mtag_l =
            MakeText(mtag, IdeaPlayModeTag(act), ui_theme::Accent(), TextSize::kSmall, true);
        lv_obj_center(mtag_l);

        lv_obj_t* wave_box =
            MakeRect(card, 220, 46, ui_theme::BgCardInset(), ui_theme::kRadiusControl);
        lv_obj_set_pos(wave_box, 210, 42);
        for (int i = 0; i < kIdeaWaveBars; ++i) {
            g_idea_play_waves[i] =
                MakeRect(wave_box, 10, 14 + (i % 3) * 6, ui_theme::Accent(), LV_RADIUS_CIRCLE);
            lv_obj_align(g_idea_play_waves[i], LV_ALIGN_LEFT_MID, 18 + i * 21, 0);
        }

        g_idea_play_hint_lbl = MakeText(card, "直接说话或点下方继续", ui_theme::TextSecondary(),
                                        TextSize::kSmall, false);
        lv_obj_set_width(g_idea_play_hint_lbl, 220);
        lv_label_set_long_mode(g_idea_play_hint_lbl, LV_LABEL_LONG_DOT);
        lv_obj_set_pos(g_idea_play_hint_lbl, 210, 96);

        /* 下区：当前问题卡片（只展示当前一题/提示，绝不堆叠聊天长文） */
        lv_obj_t* qbox = MakeRect(card, 420, 134, ui_theme::BgCardInset(), ui_theme::kRadiusInset);
        lv_obj_set_pos(qbox, 12, 128);

        lv_obj_t* qcap = MakeText(qbox, act.title, ui_theme::Accent(), TextSize::kSmall, true);
        lv_obj_set_pos(qcap, 14, 10);

        g_idea_play_prompt_lbl =
            MakeText(qbox, IdeaPlayStarterPrompt(act, g_idea_offline_prompt_idx),
                     ui_theme::TextPrimary(), TextSize::kBody, false);
        lv_obj_set_width(g_idea_play_prompt_lbl, 392);
        lv_label_set_long_mode(g_idea_play_prompt_lbl, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_line_space(g_idea_play_prompt_lbl, 4, 0);
        lv_obj_set_pos(g_idea_play_prompt_lbl, 14, 36);

        /* 底部大按钮：点我说话 / 下一题 + 换个游戏 / 我完成了 / 返回盲盒 */
        lv_obj_t* b_mic = MakePrimaryButton(g_idea_stage_root, 432, 44, "点我说话 / 下一题",
                                            OnIdeaPlayTalk, nullptr, ui_theme::kRadiusPill);
        lv_obj_set_pos(b_mic, 24, 372);
        g_idea_play_mic_lbl = lv_obj_get_child(b_mic, 0);

        lv_obj_t* b_sw = MakeGhostButton(g_idea_stage_root, 134, 40, "换个游戏",
                                         OnIdeaPlaySwitchGame, nullptr, ui_theme::kRadiusPill);
        lv_obj_set_pos(b_sw, 30, 422);

        lv_obj_t* b_dn =
            MakeRect(g_idea_stage_root, 134, 40, ui_theme::AccentSoft(), ui_theme::kRadiusPill);
        lv_obj_set_style_border_width(b_dn, ui_theme::kBorderW, 0);
        lv_obj_set_style_border_color(b_dn, ui_theme::AccentBorder(), 0);
        lv_obj_set_style_border_opa(b_dn, LV_OPA_COVER, 0);
        lv_obj_set_pos(b_dn, 173, 422);
        EnableClick(b_dn, OnIdeaMarkDone, nullptr);
        lv_obj_t* dnl = MakeText(b_dn, "我完成了", ui_theme::Accent(), TextSize::kBody, true);
        lv_obj_center(dnl);

        lv_obj_t* b_bk = MakeGhostButton(g_idea_stage_root, 134, 40, "返回盲盒",
                                         OnIdeaBackToRecommend, nullptr, ui_theme::kRadiusPill);
        lv_obj_set_pos(b_bk, 316, 422);

        IdeaBoxSyncLiveAi(QueryDeviceInfo());
        UpdateIdeaAnimTimerState();
        return;
    }

    /* ==================== 阶段 3：完成挑战（金星奖杯庆祝 + 温和鼓励 + 3 大按钮，无积分排名）
     * ==================== */
    lv_obj_t* back = MakeBackButton(g_idea_stage_root, OnIdeaBackToRecommend);
    lv_obj_set_pos(back, kCardX, 46);
    lv_obj_t* htitle =
        MakeHeaderTitle(g_idea_stage_root, "挑战完成", ui_theme::TextStatusBar());
    lv_obj_align(htitle, LV_ALIGN_TOP_MID, 0, kHeaderTitleY);

    char tbuf[28];
    std::snprintf(tbuf, sizeof(tbuf), "今日 %d 次", stats.today_completed);
    lv_obj_t* tbadge =
        MakeRect(g_idea_stage_root, 78, 30, ui_theme::AccentSoft(), LV_RADIUS_CIRCLE);
    ui_theme::ApplyPaperStamp(tbadge, ui_theme::AccentSoft(), ui_theme::AccentBorder());
    lv_obj_set_pos(tbadge, ui_theme::kScreenW - kCardX - 78, 49);
    EnableClick(tbadge, OnIdeaOpenStats, nullptr);
    lv_obj_t* tbl = MakeText(tbadge, tbuf, ui_theme::Accent(), TextSize::kSmall, true);
    lv_obj_center(tbl);

    /* 庆祝主卡片（y=88..364, 444×276） */
    lv_obj_t* card = MakeCard(g_idea_stage_root, kCardW, 276, ui_theme::kRadiusHero);
    lv_obj_set_pos(card, kCardX, 88);

    /* 3D 金星奖杯气球庆祝插图 */
    CreateIdeaArtBanner(card, 42, 12, 360, 162, 16, ideabox_art::ArtId::kCelebrate, 412);

    /* 轻量彩色闪烁小礼花圆点（无阴影、极低开销） */
    static const int kSpX[kIdeaSparkles] = {16, 20, 414, 412, 18, 414};
    static const int kSpY[kIdeaSparkles] = {24, 96, 26, 102, 154, 152};
    static const uint32_t kSpCol[kIdeaSparkles] = {0xF5B942, 0xFF7B72, 0x56B881,
                                                   0x5FA8E8, 0xF29F58, 0xB388EB};
    for (int i = 0; i < kIdeaSparkles; ++i) {
        g_idea_sparkles[i] = MakeRect(card, 12, 12, lv_color_hex(kSpCol[i]), LV_RADIUS_CIRCLE);
        lv_obj_set_pos(g_idea_sparkles[i], kSpX[i], kSpY[i]);
    }

    lv_obj_t* cheer =
        MakeText(card, "太棒啦！你完成啦！", ui_theme::Accent(), TextSize::kTitle, true);
    lv_obj_align(cheer, LV_ALIGN_TOP_MID, 0, 182);

    std::string praise_line = g_idea_celebrate_praise.empty()
                                  ? ("「" + std::string(act.title) + "」玩得真棒，给你大大的赞！")
                                  : g_idea_celebrate_praise;
    lv_obj_t* pl =
        MakeText(card, praise_line.c_str(), ui_theme::TextPrimary(), TextSize::kBody, false);
    lv_obj_set_width(pl, 404);
    lv_label_set_long_mode(pl, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(pl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_line_space(pl, 3, 0);
    lv_obj_align(pl, LV_ALIGN_TOP_MID, 0, 222);

    /* 底部操作按钮：换个挑战 / 再玩一次 / 返回盲盒 */
    lv_obj_t* b_chg = MakePrimaryButton(g_idea_stage_root, 432, 44, "换个挑战", OnIdeaNext, nullptr,
                                        ui_theme::kRadiusPill);
    lv_obj_set_pos(b_chg, 24, 372);

    lv_obj_t* b_again = MakeGhostButton(g_idea_stage_root, 202, 40, "再玩一次", OnIdeaReplaySame,
                                        nullptr, ui_theme::kRadiusPill);
    lv_obj_set_pos(b_again, 32, 422);

    lv_obj_t* b_home = MakeGhostButton(g_idea_stage_root, 202, 40, "返回盲盒",
                                       OnIdeaBackToRecommend, nullptr, ui_theme::kRadiusPill);
    lv_obj_set_pos(b_home, 246, 422);

    UpdateIdeaAnimTimerState();
}

void CreateIdeaBoxPage(lv_obj_t* parent) {
    AddBackground(parent);
    CreateStatusBar(parent);

    /* 全页可切换阶段容器（承载 Header + 内容卡 + 底部大按钮，模态框浮在其上） */
    g_idea_stage_root = lv_obj_create(parent);
    Reset(g_idea_stage_root);
    lv_obj_set_size(g_idea_stage_root, ui_theme::kScreenW, ui_theme::kScreenH);
    lv_obj_set_pos(g_idea_stage_root, 0, 0);
    lv_obj_set_style_bg_opa(g_idea_stage_root, LV_OPA_TRANSP, 0);
    lv_obj_clear_flag(g_idea_stage_root, LV_OBJ_FLAG_SCROLLABLE);

    if (g_idea_anim_timer == nullptr) {
        g_idea_anim_timer = lv_timer_create(IdeaAnimTimerCb, 180, nullptr);
        lv_timer_pause(g_idea_anim_timer);
    }

    /* 条件筛选弹层 */
    g_idea_filter_modal = MakeRect(parent, 480, 480, ui_theme::ModalScrim(), 0, 125);
    lv_obj_set_pos(g_idea_filter_modal, 0, 0);
    EnableClick(g_idea_filter_modal, OnIdeaModalClose, nullptr);

    lv_obj_t* fcard = MakeCard(g_idea_filter_modal, 428, 374, ui_theme::kRadiusHero);
    lv_obj_center(fcard);
    EnableClick(fcard, nullptr);
    lv_obj_clear_flag(fcard, LV_OBJ_FLAG_EVENT_BUBBLE);

    lv_obj_t* ft =
        MakeText(fcard, "筛选你想玩的活动", ui_theme::TextPrimary(), TextSize::kBody, false);
    lv_obj_set_pos(ft, 20, 14);

    auto make_chip = [](lv_obj_t* p, int x, int y, int w, const char* txt, lv_event_cb_t cb,
                        intptr_t val) {
        lv_obj_t* b = MakeRect(p, w, 32, ui_theme::BgCardInset(), LV_RADIUS_CIRCLE);
        lv_obj_set_style_border_width(b, 1, 0);
        lv_obj_set_style_border_color(b, ui_theme::BorderCard(), 0);
        lv_obj_set_style_border_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_pos(b, x, y);
        EnableClick(b, cb, reinterpret_cast<void*>(val));
        lv_obj_t* l = MakeText(b, txt, ui_theme::TextPrimary(), TextSize::kSmall, true);
        lv_obj_center(l);
        return b;
    };

    lv_obj_set_pos(MakeText(fcard, "时长", ui_theme::TextSecondary(), TextSize::kSmall, false), 20,
                   50);
    static const char* kDurTxt[5] = {"不限", "5分", "10分", "15分", "30分"};
    static const int kDurVal[5] = {0, 5, 10, 15, 30};
    for (int i = 0; i < 5; ++i) {
        g_idea_dur_btns[i] =
            make_chip(fcard, 20 + i * 79, 72, 72, kDurTxt[i], OnIdeaFilterDur, kDurVal[i]);
    }

    lv_obj_set_pos(MakeText(fcard, "场景", ui_theme::TextSecondary(), TextSize::kSmall, false), 20,
                   114);
    static const char* kScTxt[3] = {"不限", "室内", "户外"};
    for (int i = 0; i < 3; ++i) {
        g_idea_scene_btns[i] =
            make_chip(fcard, 20 + i * 96, 136, 86, kScTxt[i], OnIdeaFilterScene, i);
    }

    lv_obj_set_pos(MakeText(fcard, "人数", ui_theme::TextSecondary(), TextSize::kSmall, false), 20,
                   178);
    static const char* kPlTxt[3] = {"不限", "独自", "亲子"};
    for (int i = 0; i < 3; ++i) {
        g_idea_players_btns[i] =
            make_chip(fcard, 20 + i * 96, 200, 86, kPlTxt[i], OnIdeaFilterPlayers, i);
    }

    lv_obj_set_pos(MakeText(fcard, "类型", ui_theme::TextSecondary(), TextSize::kSmall, false), 20,
                   242);
    static const char* kStTxt[5] = {"不限", "安静", "运动", "动脑", "动手"};
    for (int i = 0; i < 5; ++i) {
        g_idea_style_btns[i] =
            make_chip(fcard, 20 + i * 79, 264, 72, kStTxt[i], OnIdeaFilterStyle, i);
    }

    lv_obj_t* fr = MakeGhostButton(fcard, 186, 40, "重置条件", OnIdeaFilterReset, nullptr,
                                   ui_theme::kRadiusPill);
    lv_obj_set_pos(fr, 20, 316);
    lv_obj_t* fa = MakePrimaryButton(fcard, 186, 40, "推荐活动", OnIdeaFilterApply, nullptr,
                                     ui_theme::kRadiusPill);
    lv_obj_set_pos(fa, 222, 316);
    lv_obj_add_flag(g_idea_filter_modal, LV_OBJ_FLAG_HIDDEN);

    /* 温和完成记录弹层（无积分排名无惩罚） */
    g_idea_done_modal = MakeRect(parent, 480, 480, ui_theme::ModalScrim(), 0, 125);
    lv_obj_set_pos(g_idea_done_modal, 0, 0);
    EnableClick(g_idea_done_modal, OnIdeaModalClose, nullptr);

    lv_obj_t* dcard = MakeCard(g_idea_done_modal, 400, 300, ui_theme::kRadiusHero);
    lv_obj_center(dcard);
    EnableClick(dcard, nullptr);
    lv_obj_clear_flag(dcard, LV_OBJ_FLAG_EVENT_BUBBLE);

    lv_obj_t* dt = MakeText(dcard, "探索记录", ui_theme::Accent(), TextSize::kTitle, true);
    lv_obj_align(dt, LV_ALIGN_TOP_MID, 0, 18);

    g_idea_done_msg = MakeText(dcard, "", ui_theme::TextPrimary(), TextSize::kBody, false);
    lv_obj_set_width(g_idea_done_msg, 356);
    lv_label_set_long_mode(g_idea_done_msg, LV_LABEL_LONG_WRAP);
    lv_obj_set_pos(g_idea_done_msg, 22, 56);

    g_idea_done_list = MakeText(dcard, "", ui_theme::TextSecondary(), TextSize::kSmall, false);
    lv_obj_set_width(g_idea_done_list, 356);
    lv_label_set_long_mode(g_idea_done_list, LV_LABEL_LONG_WRAP);
    lv_obj_set_pos(g_idea_done_list, 22, 120);

    lv_obj_t* dclose = MakePrimaryButton(dcard, 356, 40, "开心收下", OnIdeaModalClose, nullptr,
                                         ui_theme::kRadiusPill);
    lv_obj_set_pos(dclose, 22, 244);
    lv_obj_add_flag(g_idea_done_modal, LV_OBJ_FLAG_HIDDEN);

#ifndef ESP_PLATFORM
    if (const char* v = std::getenv("XZS_IDEABOX_VIEW"); v != nullptr) {
        if (std::strcmp(v, "challenge") == 0) {
            ideabox::IdeaBoxApp::GetInstance().StartChallenge();
            g_idea_view = IdeaView::kChallenge;
        } else if (std::strcmp(v, "play") == 0) {
            ideabox::IdeaBoxApp::GetInstance().EnterPlay();
            g_idea_view = IdeaView::kPlay;
        } else if (std::strcmp(v, "celebrate") == 0) {
            g_idea_celebrate_praise = "完成得真出色！下次想玩什么都可以打开盲盒哦！";
            ideabox::IdeaBoxApp::GetInstance().SetStage(ideabox::Stage::kCelebrate);
            g_idea_view = IdeaView::kCelebrate;
        } else {
            ideabox::IdeaBoxApp::GetInstance().SetStage(ideabox::Stage::kRecommend);
            g_idea_view = IdeaView::kRecommend;
        }
    }
#endif

    IdeaBoxRender();
}

/* ================= 日常提醒页面（12 模板 + 上学准备流程 + 喝水提醒 + 安静时段） =================
 */
int g_routine_tab = 0; /* 0=事项, 1=上学准备, 2=喝水 */
lv_obj_t* g_routine_tab_btns[3] = {};
lv_obj_t* g_routine_content = nullptr;
lv_obj_t* g_routine_bottom_bar = nullptr;
lv_obj_t* g_routine_preset_modal = nullptr;
lv_obj_t* g_routine_edit_modal = nullptr;
lv_obj_t* g_routine_edit_title = nullptr;
lv_obj_t* g_routine_edit_name_lbl = nullptr;
lv_obj_t* g_routine_edit_h_lbl = nullptr;
lv_obj_t* g_routine_edit_m_lbl = nullptr;
lv_obj_t* g_routine_edit_rep_lbl = nullptr;
lv_obj_t* g_routine_edit_adv_lbl = nullptr;
lv_obj_t* g_routine_edit_int_lbl = nullptr;
lv_obj_t* g_routine_quiet_modal = nullptr;
lv_obj_t* g_routine_quiet_lbl = nullptr;
lv_obj_t* g_routine_school_modal = nullptr;
lv_obj_t* g_routine_school_name_lbl = nullptr;
lv_obj_t* g_routine_school_h_lbl = nullptr;
lv_obj_t* g_routine_school_m_lbl = nullptr;
unsigned g_routine_seen_rev = 0xFFFFFFFFu;

/* 编辑态缓存 */
uint64_t g_rt_edit_id = 0;
int g_rt_edit_name_idx = 0;
std::string g_rt_edit_name = "起床";
int g_rt_edit_h = 8;
int g_rt_edit_m = 0;
uint8_t g_rt_edit_mask = routine::kMaskDaily;
int g_rt_edit_adv = 0;
int g_rt_edit_int = 0;
int g_rt_school_edit_idx = 0;
int g_rt_school_edit_h = 7;
int g_rt_school_edit_m = 0;
routine::QuietHours g_rt_edit_quiet{};

/* 跨页温柔提醒弹层（知道啦 / 稍后提醒 / 完成了 / 今天跳过 / 喝好了） */
lv_obj_t* g_routine_prompt_modal = nullptr;
lv_obj_t* g_routine_prompt_title = nullptr;
lv_obj_t* g_routine_prompt_detail = nullptr;
lv_obj_t* g_routine_prompt_done_lbl = nullptr;
lv_obj_t* g_routine_prompt_ack_btn = nullptr;

void CloseRoutineModals() {
    auto hide = [](lv_obj_t* m) {
        if (m != nullptr && lv_obj_is_valid(m)) {
            lv_obj_add_flag(m, LV_OBJ_FLAG_HIDDEN);
        }
    };
    hide(g_routine_preset_modal);
    hide(g_routine_edit_modal);
    hide(g_routine_quiet_modal);
    hide(g_routine_school_modal);
}

void SyncRoutineEditVisuals() {
    char buf[32];
    if (g_routine_edit_name_lbl != nullptr && lv_obj_is_valid(g_routine_edit_name_lbl)) {
        SetLabelIfChanged(g_routine_edit_name_lbl, g_rt_edit_name.c_str());
    }
    if (g_routine_edit_h_lbl != nullptr && lv_obj_is_valid(g_routine_edit_h_lbl)) {
        std::snprintf(buf, sizeof(buf), "%02d", g_rt_edit_h);
        SetLabelIfChanged(g_routine_edit_h_lbl, buf);
    }
    if (g_routine_edit_m_lbl != nullptr && lv_obj_is_valid(g_routine_edit_m_lbl)) {
        std::snprintf(buf, sizeof(buf), "%02d", g_rt_edit_m);
        SetLabelIfChanged(g_routine_edit_m_lbl, buf);
    }
    if (g_routine_edit_rep_lbl != nullptr && lv_obj_is_valid(g_routine_edit_rep_lbl)) {
        SetLabelIfChanged(g_routine_edit_rep_lbl,
                          ("重复：" + routine::RoutineApp::RepeatText(g_rt_edit_mask)).c_str());
    }
    if (g_routine_edit_adv_lbl != nullptr && lv_obj_is_valid(g_routine_edit_adv_lbl)) {
        std::snprintf(buf, sizeof(buf), "提前：%d分", g_rt_edit_adv);
        SetLabelIfChanged(g_routine_edit_adv_lbl, buf);
    }
    if (g_routine_edit_int_lbl != nullptr && lv_obj_is_valid(g_routine_edit_int_lbl)) {
        if (g_rt_edit_int <= 0) {
            SetLabelIfChanged(g_routine_edit_int_lbl, "间隔：不重复");
        } else {
            std::snprintf(buf, sizeof(buf), "间隔：每%d分", g_rt_edit_int);
            SetLabelIfChanged(g_routine_edit_int_lbl, buf);
        }
    }
}

void OpenRoutineEditor(uint64_t id) {
    if (g_routine_edit_modal == nullptr || !lv_obj_is_valid(g_routine_edit_modal)) {
        return;
    }
    g_rt_edit_id = id;
    if (id != 0) {
        for (const auto& it : routine::RoutineApp::GetInstance().ListItems()) {
            if (it.id == id) {
                g_rt_edit_name = it.name;
                g_rt_edit_h = it.hour;
                g_rt_edit_m = it.minute;
                g_rt_edit_mask = it.weekday_mask;
                g_rt_edit_adv = it.advance_min;
                g_rt_edit_int = it.repeat_interval_min;
                break;
            }
        }
        SetLabelIfChanged(g_routine_edit_title, "修改日常提醒");
    } else {
        const auto& presets = routine::RoutineApp::Presets();
        const auto& p = presets[g_rt_edit_name_idx % presets.size()];
        g_rt_edit_name = p.name;
        g_rt_edit_h = p.default_hour;
        g_rt_edit_m = p.default_minute;
        g_rt_edit_mask = p.default_mask;
        g_rt_edit_adv = p.default_advance_min;
        g_rt_edit_int = 0;
        SetLabelIfChanged(g_routine_edit_title, "新建日常提醒");
    }
    SyncRoutineEditVisuals();
    lv_obj_clear_flag(g_routine_edit_modal, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(g_routine_edit_modal);
}

lv_timer_t* g_routine_voice_timer = nullptr;
std::string g_routine_pending_voice;
bool g_routine_pending_only_if_idle = false;
bool g_routine_render_pending = false;

void AsyncRoutineRender(void*) {
    g_routine_render_pending = false;
    RoutineRender();
}

void ScheduleRoutineRender() {
    if (g_routine_render_pending) {
        return;
    }
    g_routine_render_pending = true;
    lv_async_call(AsyncRoutineRender, nullptr);
}

void CancelRoutineVoice(bool disconnect_session) {
    g_routine_pending_voice.clear();
    g_routine_pending_only_if_idle = false;
    if (g_routine_voice_timer != nullptr) {
        lv_timer_delete(g_routine_voice_timer);
        g_routine_voice_timer = nullptr;
    }
    if (disconnect_session) {
#ifdef ESP_PLATFORM
        Application::GetInstance().EndVoiceSession();
#endif
    }
}

void RoutineVoiceTimerCb(lv_timer_t* timer) {
    lv_timer_delete(timer);
    g_routine_voice_timer = nullptr;
    const std::string trigger = g_routine_pending_voice;
    const bool only_if_idle = g_routine_pending_only_if_idle;
    g_routine_pending_voice.clear();
    g_routine_pending_only_if_idle = false;

    if (trigger.empty()) {
        return;
    }
    const UiManager& ui = UiManager::GetInstance();
    if (!ui.IsPageVisible() || ui.CurrentPageId() != "routine") {
        return;
    }
#ifdef ESP_PLATFORM
    if (!WifiManager::GetInstance().IsConnected()) {
        return;
    }
    auto& app = Application::GetInstance();
    if (only_if_idle && app.GetDeviceState() != kDeviceStateIdle) {
        return;
    }
    app.PromptVoice(trigger, true);
#else
    (void)only_if_idle;
    if (XzClient::Get().IsConnected()) {
        XzClient::Get().SendText(trigger);
    }
#endif
}

void ScheduleRoutineVoice(const char* trigger, uint32_t delay_ms, bool only_if_idle = false) {
    CancelRoutineVoice(false);
    if (trigger == nullptr || trigger[0] == '\0') {
        return;
    }
    g_routine_pending_voice = trigger;
    g_routine_pending_only_if_idle = only_if_idle;
    g_routine_voice_timer = lv_timer_create(RoutineVoiceTimerCb, delay_ms, nullptr);
}

void OnRoutineTabClick(lv_event_t* e) {
    g_routine_tab = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    ScheduleRoutineRender();
    if (g_routine_tab == 1) {
        ScheduleRoutineVoice("查看上学准备", 300, false);
    } else if (g_routine_tab == 2) {
        ScheduleRoutineVoice("查看喝水提醒", 300, false);
    } else {
        ScheduleRoutineVoice("查看日常提醒", 300, false);
    }
}

void OnRoutineOpenPresets(lv_event_t*) {
    if (g_routine_preset_modal != nullptr && lv_obj_is_valid(g_routine_preset_modal)) {
        lv_obj_clear_flag(g_routine_preset_modal, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(g_routine_preset_modal);
    }
}

void OnRoutineOpenCustom(lv_event_t*) { OpenRoutineEditor(0); }

void OnRoutinePresetPick(lv_event_t* e) {
    const int idx = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    const auto& presets = routine::RoutineApp::Presets();
    if (idx >= 0 && idx < static_cast<int>(presets.size())) {
        const auto& p = presets[idx];
        routine::RoutineApp::GetInstance().AddItem(p.name, p.default_hour, p.default_minute,
                                                   p.default_mask, p.default_advance_min, 0);
    }
    CloseRoutineModals();
    ScheduleRoutineRender();
}

void OnRoutineItemEdit(lv_event_t* e) {
    const uint64_t id =
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(e)));
    OpenRoutineEditor(id);
}

void OnRoutineItemToggle(lv_event_t* e) {
    const uint64_t id =
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(e)));
    for (const auto& it : routine::RoutineApp::GetInstance().ListItems()) {
        if (it.id == id) {
            routine::RoutineApp::GetInstance().SetItemEnabled(id, !it.enabled);
            break;
        }
    }
    ScheduleRoutineRender();
}

void OnRoutineItemDelete(lv_event_t* e) {
    const uint64_t id =
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(e)));
    routine::RoutineApp::GetInstance().RemoveItem(id);
    ScheduleRoutineRender();
}

void OnRoutineEditNameCycle(lv_event_t*) {
    static const char* kCustomNames[] = {
        "起床", "刷牙",     "洗脸",     "吃早餐", "准备上学", "检查书包", "喝水",   "眼睛休息",
        "运动", "整理玩具", "整理书包", "睡觉",   "练钢琴",   "阅读时间", "写作业", "带美术作业"};
    constexpr int kCount = static_cast<int>(sizeof(kCustomNames) / sizeof(kCustomNames[0]));
    g_rt_edit_name_idx = (g_rt_edit_name_idx + 1) % kCount;
    g_rt_edit_name = kCustomNames[g_rt_edit_name_idx];
    SyncRoutineEditVisuals();
}

void OnRoutineEditStepH(lv_event_t* e) {
    const int d = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    g_rt_edit_h = (g_rt_edit_h + d + 24) % 24;
    SyncRoutineEditVisuals();
}

void OnRoutineEditStepM(lv_event_t* e) {
    const int d = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    g_rt_edit_m = (g_rt_edit_m + d + 60) % 60;
    SyncRoutineEditVisuals();
}

void OnRoutineEditRepCycle(lv_event_t*) {
    static const uint8_t kMasks[5] = {routine::kMaskDaily, routine::kMaskWeekday,
                                      routine::kMaskWeekend, routine::kMaskOnce,
                                      0x2A /* 周一三五 */};
    int next = 0;
    for (int i = 0; i < 5; ++i) {
        if (g_rt_edit_mask == kMasks[i]) {
            next = (i + 1) % 5;
            break;
        }
    }
    g_rt_edit_mask = kMasks[next];
    SyncRoutineEditVisuals();
}

void OnRoutineEditAdvCycle(lv_event_t*) {
    static const int kAdvs[4] = {0, 5, 10, 15};
    int next = 0;
    for (int i = 0; i < 4; ++i) {
        if (g_rt_edit_adv == kAdvs[i]) {
            next = (i + 1) % 4;
            break;
        }
    }
    g_rt_edit_adv = kAdvs[next];
    SyncRoutineEditVisuals();
}

void OnRoutineEditIntCycle(lv_event_t*) {
    static const int kInts[4] = {0, 5, 10, 15};
    int next = 0;
    for (int i = 0; i < 4; ++i) {
        if (g_rt_edit_int == kInts[i]) {
            next = (i + 1) % 4;
            break;
        }
    }
    g_rt_edit_int = kInts[next];
    SyncRoutineEditVisuals();
}

void OnRoutineEditSave(lv_event_t*) {
    auto& r = routine::RoutineApp::GetInstance();
    if (g_rt_edit_id != 0) {
        r.UpdateItem(g_rt_edit_id, g_rt_edit_name, g_rt_edit_h, g_rt_edit_m, g_rt_edit_mask,
                     g_rt_edit_adv, g_rt_edit_int);
    } else {
        r.AddItem(g_rt_edit_name, g_rt_edit_h, g_rt_edit_m, g_rt_edit_mask, g_rt_edit_adv,
                  g_rt_edit_int);
    }
    CloseRoutineModals();
    RoutineRender();
}

void SyncQuietModalVisuals() {
    if (g_routine_quiet_lbl == nullptr || !lv_obj_is_valid(g_routine_quiet_lbl)) {
        return;
    }
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%s  %02d:%02d ~ %02d:%02d",
                  g_rt_edit_quiet.enabled ? "已开启" : "已关闭", g_rt_edit_quiet.start_hour,
                  g_rt_edit_quiet.start_minute, g_rt_edit_quiet.end_hour,
                  g_rt_edit_quiet.end_minute);
    SetLabelIfChanged(g_routine_quiet_lbl, buf);
}

void OnRoutineOpenQuiet(lv_event_t*) {
    if (g_routine_quiet_modal == nullptr || !lv_obj_is_valid(g_routine_quiet_modal)) {
        return;
    }
    g_rt_edit_quiet = routine::RoutineApp::GetInstance().GetQuietHours();
    SyncQuietModalVisuals();
    lv_obj_clear_flag(g_routine_quiet_modal, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(g_routine_quiet_modal);
}

void OnQuietToggle(lv_event_t*) {
    g_rt_edit_quiet.enabled = !g_rt_edit_quiet.enabled;
    SyncQuietModalVisuals();
}

void OnQuietStartStep(lv_event_t* e) {
    const int d = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    int m = (g_rt_edit_quiet.start_hour * 60 + g_rt_edit_quiet.start_minute + d + 1440) % 1440;
    g_rt_edit_quiet.start_hour = m / 60;
    g_rt_edit_quiet.start_minute = m % 60;
    SyncQuietModalVisuals();
}

void OnQuietEndStep(lv_event_t* e) {
    const int d = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    int m = (g_rt_edit_quiet.end_hour * 60 + g_rt_edit_quiet.end_minute + d + 1440) % 1440;
    g_rt_edit_quiet.end_hour = m / 60;
    g_rt_edit_quiet.end_minute = m % 60;
    SyncQuietModalVisuals();
}

void OnQuietSave(lv_event_t*) {
    routine::RoutineApp::GetInstance().SetQuietHours(g_rt_edit_quiet);
    CloseRoutineModals();
    RoutineRender();
}

void OnSchoolToggleEnabled(lv_event_t*) {
    const auto sp = routine::RoutineApp::GetInstance().GetSchoolPlan();
    routine::RoutineApp::GetInstance().SetSchoolEnabled(!sp.enabled);
    ScheduleRoutineRender();
}

void OnSchoolToggleWeekend(lv_event_t*) {
    const auto sp = routine::RoutineApp::GetInstance().GetSchoolPlan();
    if (sp.auto_pause_weekend && sp.weekday_mask == routine::kMaskWeekday) {
        routine::RoutineApp::GetInstance().SetSchoolWeekdays(routine::kMaskDaily, false);
    } else {
        routine::RoutineApp::GetInstance().SetSchoolWeekdays(routine::kMaskWeekday, true);
    }
    ScheduleRoutineRender();
}

void OnSchoolStepDone(lv_event_t* e) {
    const int idx = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    routine::RoutineApp::GetInstance().MarkSchoolStep(idx, routine::StepState::kDone);
    ScheduleRoutineRender();
    ScheduleRoutineVoice("查看上学准备", 260, false);
}

void OnSchoolStepSkip(lv_event_t* e) {
    const int idx = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    routine::RoutineApp::GetInstance().MarkSchoolStep(idx, routine::StepState::kSkipped);
    ScheduleRoutineRender();
}

void OnSchoolStepSnooze(lv_event_t* e) {
    const int idx = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    routine::RoutineApp::GetInstance().SnoozeSchoolStep(idx, 5);
    ScheduleRoutineRender();
}

void SyncSchoolModalVisuals() {
    char buf[16];
    if (g_routine_school_h_lbl != nullptr && lv_obj_is_valid(g_routine_school_h_lbl)) {
        std::snprintf(buf, sizeof(buf), "%02d", g_rt_school_edit_h);
        SetLabelIfChanged(g_routine_school_h_lbl, buf);
    }
    if (g_routine_school_m_lbl != nullptr && lv_obj_is_valid(g_routine_school_m_lbl)) {
        std::snprintf(buf, sizeof(buf), "%02d", g_rt_school_edit_m);
        SetLabelIfChanged(g_routine_school_m_lbl, buf);
    }
}

void OnSchoolStepEdit(lv_event_t* e) {
    if (g_routine_school_modal == nullptr || !lv_obj_is_valid(g_routine_school_modal)) {
        return;
    }
    const int idx = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    const auto sp = routine::RoutineApp::GetInstance().GetSchoolPlan();
    if (idx < 0 || idx >= static_cast<int>(sp.steps.size())) {
        return;
    }
    g_rt_school_edit_idx = idx;
    g_rt_school_edit_h = sp.steps[idx].hour;
    g_rt_school_edit_m = sp.steps[idx].minute;
    if (g_routine_school_name_lbl != nullptr && lv_obj_is_valid(g_routine_school_name_lbl)) {
        SetLabelIfChanged(g_routine_school_name_lbl, ("调整时间：" + sp.steps[idx].name).c_str());
    }
    SyncSchoolModalVisuals();
    lv_obj_clear_flag(g_routine_school_modal, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(g_routine_school_modal);
}

void OnSchoolEditH(lv_event_t* e) {
    const int d = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    g_rt_school_edit_h = (g_rt_school_edit_h + d + 24) % 24;
    SyncSchoolModalVisuals();
}

void OnSchoolEditM(lv_event_t* e) {
    const int d = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    g_rt_school_edit_m = (g_rt_school_edit_m + d + 60) % 60;
    SyncSchoolModalVisuals();
}

void OnSchoolEditSave(lv_event_t*) {
    const auto sp = routine::RoutineApp::GetInstance().GetSchoolPlan();
    if (g_rt_school_edit_idx >= 0 && g_rt_school_edit_idx < static_cast<int>(sp.steps.size())) {
        routine::RoutineApp::GetInstance().UpdateSchoolStep(
            g_rt_school_edit_idx, sp.steps[g_rt_school_edit_idx].name, g_rt_school_edit_h,
            g_rt_school_edit_m, true);
    }
    CloseRoutineModals();
    RoutineRender();
}

void OnWaterDrankClick(lv_event_t*) {
    routine::RoutineApp::GetInstance().ConfirmWaterDrank();
    ScheduleRoutineRender();
}

void OnWaterToggleClick(lv_event_t*) {
    const auto w = routine::RoutineApp::GetInstance().GetWaterConfig();
    routine::RoutineApp::GetInstance().SetWaterConfig(!w.enabled, w.interval_min, w.start_hour,
                                                      w.start_minute, w.end_hour, w.end_minute,
                                                      w.use_fixed_times, w.fixed_minutes_of_day);
    ScheduleRoutineRender();
}

void OnWaterIntervalCycle(lv_event_t*) {
    static const int kIvs[4] = {30, 45, 60, 90};
    const auto w = routine::RoutineApp::GetInstance().GetWaterConfig();
    int next = 0;
    for (int i = 0; i < 4; ++i) {
        if (w.interval_min == kIvs[i]) {
            next = (i + 1) % 4;
            break;
        }
    }
    routine::RoutineApp::GetInstance().SetWaterConfig(
        w.enabled, kIvs[next], w.start_hour, w.start_minute, w.end_hour, w.end_minute, false);
    ScheduleRoutineRender();
}

void OnWaterWindowCycle(lv_event_t*) {
    static const int kStarts[3] = {7, 8, 9};
    static const int kEnds[3] = {20, 20, 21};
    const auto w = routine::RoutineApp::GetInstance().GetWaterConfig();
    int next = 0;
    for (int i = 0; i < 3; ++i) {
        if (w.start_hour == kStarts[i] && w.end_hour == kEnds[i]) {
            next = (i + 1) % 3;
            break;
        }
    }
    routine::RoutineApp::GetInstance().SetWaterConfig(w.enabled, w.interval_min, kStarts[next], 0,
                                                      kEnds[next], 0, w.use_fixed_times,
                                                      w.fixed_minutes_of_day);
    ScheduleRoutineRender();
}

void OnRoutineModalClose(lv_event_t*) { CloseRoutineModals(); }

void RoutineRender() {
    auto& app = routine::RoutineApp::GetInstance();
    app.Initialize();
    g_routine_seen_rev = app.Revision();

    for (int i = 0; i < 3; ++i) {
        StyleFilterChip(g_routine_tab_btns[i], i == g_routine_tab);
    }
    if (g_routine_bottom_bar != nullptr && lv_obj_is_valid(g_routine_bottom_bar)) {
        if (g_routine_tab == 0) {
            lv_obj_clear_flag(g_routine_bottom_bar, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(g_routine_bottom_bar, LV_OBJ_FLAG_HIDDEN);
        }
    }

    if (g_routine_content == nullptr || !lv_obj_is_valid(g_routine_content)) {
        return;
    }
    lv_obj_set_height(g_routine_content, g_routine_tab == 0 ? 276 : 342);
    lv_obj_clean(g_routine_content);
    lv_obj_scroll_to_y(g_routine_content, 0, LV_ANIM_OFF);

    constexpr int kW = 444;
    int y = 0;

    if (g_routine_tab == 0) {
        /* 安静时段横条 */
        const auto q = app.GetQuietHours();
        lv_obj_t* qcard = MakeCard(g_routine_content, kW, 44, ui_theme::kRadiusInset);
        lv_obj_set_pos(qcard, 0, y);
        EnableClick(qcard, OnRoutineOpenQuiet, nullptr);
        char qbuf[64];
        std::snprintf(qbuf, sizeof(qbuf), "安静时段：%s (%02d:%02d~%02d:%02d)",
                      q.enabled ? "已开启" : "已关闭", q.start_hour, q.start_minute, q.end_hour,
                      q.end_minute);
        lv_obj_t* ql = MakeText(qcard, qbuf, ui_theme::TextSecondary(), TextSize::kSmall, false);
        lv_obj_align(ql, LV_ALIGN_LEFT_MID, 14, 0);
        lv_obj_t* qedit = MakeText(qcard, "调整 >", ui_theme::Accent(), TextSize::kSmall, false);
        lv_obj_align(qedit, LV_ALIGN_RIGHT_MID, -14, 0);
        y += 52;

        const auto items = app.ListItems();
        if (items.empty()) {
            lv_obj_t* empty = MakeCard(g_routine_content, kW, 110, ui_theme::kRadiusCard);
            lv_obj_set_pos(empty, 0, y);
            lv_obj_t* el =
                MakeText(empty, "还没有日常提醒\n点击下方「+ 模板添加」快速选用 12 种生活习惯",
                         ui_theme::TextSecondary(), TextSize::kBody, true);
            lv_obj_set_width(el, kW - 36);
            lv_obj_set_style_text_align(el, LV_TEXT_ALIGN_CENTER, 0);
            lv_label_set_long_mode(el, LV_LABEL_LONG_WRAP);
            lv_obj_center(el);
            return;
        }

        for (const auto& it : items) {
            lv_obj_t* card = MakeCard(g_routine_content, kW, 72, ui_theme::kRadiusCard);
            lv_obj_set_pos(card, 0, y);
            EnableClick(card, OnRoutineItemEdit,
                        reinterpret_cast<void*>(static_cast<uintptr_t>(it.id)));

            char tbuf[8];
            std::snprintf(tbuf, sizeof(tbuf), "%02d:%02d", it.hour, it.minute);
            lv_obj_t* tl = MakeDigits(
                card, tbuf, it.enabled ? ui_theme::TextPrimary() : ui_theme::TextMuted(), 24);
            lv_obj_align(tl, LV_ALIGN_LEFT_MID, 14, 0);

            lv_obj_t* nl = MakeText(card, it.name.c_str(),
                                    it.enabled ? ui_theme::TextPrimary() : ui_theme::TextMuted(),
                                    TextSize::kBody, false);
            lv_obj_set_width(nl, 180);
            lv_label_set_long_mode(nl, LV_LABEL_LONG_DOT);
            lv_obj_align(nl, LV_ALIGN_TOP_LEFT, 108, 10);

            std::string sub = routine::RoutineApp::RepeatText(it.weekday_mask);
            if (it.advance_min > 0) {
                sub += " · 提前" + std::to_string(it.advance_min) + "分";
            }
            if (it.repeat_interval_min > 0) {
                sub += " · 每" + std::to_string(it.repeat_interval_min) + "分";
            }
            lv_obj_t* sl =
                MakeText(card, sub.c_str(), ui_theme::TextSecondary(), TextSize::kSmall, false);
            lv_obj_set_width(sl, 188);
            lv_label_set_long_mode(sl, LV_LABEL_LONG_DOT);
            lv_obj_align(sl, LV_ALIGN_TOP_LEFT, 108, 40);

            lv_obj_t* sw = MakeSwitch(card, it.enabled, nullptr);
            lv_obj_add_event_cb(sw, OnRoutineItemToggle, LV_EVENT_CLICKED,
                                reinterpret_cast<void*>(static_cast<uintptr_t>(it.id)));
            lv_obj_align(sw, LV_ALIGN_RIGHT_MID, -56, 0);
            lv_obj_clear_flag(sw, LV_OBJ_FLAG_EVENT_BUBBLE);

            lv_obj_t* del = MakeRect(card, 34, 34, ui_theme::BgCardInset(), 10);
            lv_obj_align(del, LV_ALIGN_RIGHT_MID, -12, 0);
            EnableClick(del, OnRoutineItemDelete,
                        reinterpret_cast<void*>(static_cast<uintptr_t>(it.id)));
            lv_obj_clear_flag(del, LV_OBJ_FLAG_EVENT_BUBBLE);
            lv_obj_t* di = MakeIcon20(del, MATERIAL_SYMBOLS_DELETE, ui_theme::TextSecondary());
            lv_obj_center(di);

            y += 80;
        }
        return;
    }

    if (g_routine_tab == 1) {
        /* 上学准备流程（可编辑分阶段步骤 + 今日进度 + 周末自动暂停） */
        const auto sp = app.GetSchoolPlan();
        const int done = app.SchoolDoneCount();
        const int active_idx = app.ActiveSchoolStepIndex();

        lv_obj_t* sum = MakeCard(g_routine_content, kW, 86, ui_theme::kRadiusCard);
        lv_obj_set_pos(sum, 0, y);
        char pbuf[48];
        std::snprintf(pbuf, sizeof(pbuf), "今日上学准备：%d / %u 步", done,
                      static_cast<unsigned>(sp.steps.size()));
        lv_obj_t* pl = MakeText(sum, pbuf,
                                sp.enabled ? ui_theme::TextPrimary() : ui_theme::TextMuted(),
                                TextSize::kBody, false);
        lv_obj_set_width(pl, 322);
        lv_label_set_long_mode(pl, LV_LABEL_LONG_DOT);
        lv_obj_align(pl, LV_ALIGN_TOP_LEFT, 14, 10);

        /* 上学准备总开关：关闭后上学准备步骤不再触发提醒。 */
        lv_obj_t* ssw = MakeSwitch(sum, sp.enabled, OnSchoolToggleEnabled);
        lv_obj_align(ssw, LV_ALIGN_TOP_RIGHT, -12, 10);
        lv_obj_clear_flag(ssw, LV_OBJ_FLAG_EVENT_BUBBLE);

        std::string rule = routine::RoutineApp::RepeatText(sp.weekday_mask) +
                           (sp.auto_pause_weekend ? " · 周末自动暂停" : " · 每天生效");
        if (!sp.enabled) {
            rule += "（已关闭）";
        } else if (!app.IsSchoolActiveToday()) {
            rule += "（今日暂停）";
        }
        lv_obj_t* rl =
            MakeText(sum, rule.c_str(), ui_theme::TextSecondary(), TextSize::kSmall, false);
        lv_obj_set_width(rl, 322);
        lv_label_set_long_mode(rl, LV_LABEL_LONG_DOT);
        lv_obj_align(rl, LV_ALIGN_TOP_LEFT, 14, 44);

        lv_obj_t* rbtn = MakeRect(sum, 84, 30, ui_theme::AccentSoft(), LV_RADIUS_CIRCLE);
        ui_theme::ApplyPaperStamp(rbtn, ui_theme::AccentSoft(), ui_theme::AccentBorder());
        lv_obj_align(rbtn, LV_ALIGN_BOTTOM_RIGHT, -12, -10);
        EnableClick(rbtn, OnSchoolToggleWeekend, nullptr);
        lv_obj_t* rbl = MakeText(rbtn, "切换星期", ui_theme::Accent(), TextSize::kSmall, true);
        lv_obj_center(rbl);
        y += 94;

        for (size_t i = 0; i < sp.steps.size(); ++i) {
            const auto& st = sp.steps[i];
            const bool is_cur = (static_cast<int>(i) == active_idx);
            const bool is_done = (st.today_state == routine::StepState::kDone);
            const bool is_skip = (st.today_state == routine::StepState::kSkipped);

            lv_obj_t* card =
                MakeCard(g_routine_content, kW, is_cur ? 84 : 58, ui_theme::kRadiusCard);
            if (is_cur) {
                lv_obj_set_style_border_color(card, ui_theme::Accent(), 0);
            }
            lv_obj_set_pos(card, 0, y);

            /* 点击左侧时间区域可修改该步骤时间 */
            lv_obj_t* tbtn = MakeRect(card, 74, 34, ui_theme::BgCardInset(), 10);
            lv_obj_set_pos(tbtn, 10, is_cur ? 12 : 12);
            EnableClick(tbtn, OnSchoolStepEdit, reinterpret_cast<void*>(static_cast<intptr_t>(i)));
            char tbuf[8];
            std::snprintf(tbuf, sizeof(tbuf), "%02d:%02d", st.hour, st.minute);
            lv_obj_t* tl = MakeText(tbtn, tbuf, ui_theme::Accent(), TextSize::kBody, true);
            lv_obj_center(tl);

            lv_obj_t* nl =
                MakeText(card, st.name.c_str(),
                         (is_done || is_skip) ? ui_theme::TextSecondary() : ui_theme::TextPrimary(),
                         TextSize::kBody, false);
            lv_obj_set_width(nl, 190);
            lv_label_set_long_mode(nl, LV_LABEL_LONG_DOT);
            lv_obj_set_pos(nl, 94, is_cur ? 12 : 18);

            if (is_cur) {
                lv_obj_t* cur_tag = MakeText(card, "当前步骤 · 点时间可改", ui_theme::Accent(),
                                             TextSize::kSmall, false);
                lv_obj_set_width(cur_tag, 190);
                lv_label_set_long_mode(cur_tag, LV_LABEL_LONG_DOT);
                lv_obj_set_pos(cur_tag, 94, 48);

                lv_obj_t* b_done = MakePrimaryButton(
                    card, 74, 32, "完成", OnSchoolStepDone,
                    reinterpret_cast<void*>(static_cast<intptr_t>(i)), LV_RADIUS_CIRCLE);
                lv_obj_align(b_done, LV_ALIGN_TOP_RIGHT, -12, 10);

                lv_obj_t* b_snz = MakeRect(card, 64, 28, ui_theme::BgCardInset(), LV_RADIUS_CIRCLE);
                lv_obj_align(b_snz, LV_ALIGN_BOTTOM_RIGHT, -84, -10);
                EnableClick(b_snz, OnSchoolStepSnooze,
                            reinterpret_cast<void*>(static_cast<intptr_t>(i)));
                lv_obj_center(
                    MakeText(b_snz, "稍后", ui_theme::TextSecondary(), TextSize::kSmall, true));

                lv_obj_t* b_skp = MakeRect(card, 64, 28, ui_theme::BgCardInset(), LV_RADIUS_CIRCLE);
                lv_obj_align(b_skp, LV_ALIGN_BOTTOM_RIGHT, -12, -10);
                EnableClick(b_skp, OnSchoolStepSkip,
                            reinterpret_cast<void*>(static_cast<intptr_t>(i)));
                lv_obj_center(
                    MakeText(b_skp, "跳过", ui_theme::TextSecondary(), TextSize::kSmall, true));
            } else {
                const char* st_txt = is_done ? "已完成" : (is_skip ? "已跳过" : "等待中");
                std::string right_s = st_txt;
                if (is_done && !st.completed_time.empty()) {
                    right_s += " " + st.completed_time;
                }
                lv_obj_t* stl = MakeText(card, right_s.c_str(),
                                         is_done ? ui_theme::Accent() : ui_theme::TextMuted(),
                                         TextSize::kSmall, false);
                lv_obj_align(stl, LV_ALIGN_RIGHT_MID, -14, 0);
            }
            y += (is_cur ? 92 : 66);
        }
        return;
    }

    /* Tab 2：喝水提醒 + 「喝好了」确认记录（明确标注仅记录确认行为） */
    const auto w = app.GetWaterConfig();
    lv_obj_t* hero = MakeCard(g_routine_content, kW, 134, ui_theme::kRadiusHero);
    lv_obj_set_pos(hero, 0, y);

    char wbuf[48];
    std::snprintf(wbuf, sizeof(wbuf), "今日确认喝水：%u 次",
                  static_cast<unsigned>(w.confirm_times.size()));
    lv_obj_t* wt = MakeText(hero, wbuf, ui_theme::TextPrimary(), TextSize::kTitle, true);
    lv_obj_align(wt, LV_ALIGN_TOP_MID, 0, 14);

    lv_obj_t* wnote = MakeText(hero, "仅记录孩子点击「喝好了」的确认行为，不代表真实饮水量",
                               ui_theme::TextSecondary(), TextSize::kSmall, true);
    lv_obj_align(wnote, LV_ALIGN_TOP_MID, 0, 48);

    lv_obj_t* drink_btn = MakePrimaryButton(hero, 240, 44, "喝好了！记录一次", OnWaterDrankClick,
                                            nullptr, ui_theme::kRadiusPill);
    lv_obj_align(drink_btn, LV_ALIGN_BOTTOM_MID, 0, -14);
    y += 144;

    /* 喝水配置卡 */
    lv_obj_t* cfg = MakeCard(g_routine_content, kW, 96, ui_theme::kRadiusCard);
    lv_obj_set_pos(cfg, 0, y);

    lv_obj_t* cl = MakeText(cfg, "喝水定时提醒", ui_theme::TextPrimary(), TextSize::kBody, false);
    lv_obj_set_pos(cl, 14, 14);
    lv_obj_t* wsw = MakeSwitch(cfg, w.enabled, OnWaterToggleClick);
    lv_obj_align(wsw, LV_ALIGN_TOP_RIGHT, -14, 12);

    char ivbuf[32];
    std::snprintf(ivbuf, sizeof(ivbuf), "间隔：每 %d 分钟", w.interval_min);
    lv_obj_t* ivbtn = MakeRect(cfg, 198, 34, ui_theme::BgCardInset(), LV_RADIUS_CIRCLE);
    lv_obj_set_pos(ivbtn, 14, 50);
    EnableClick(ivbtn, OnWaterIntervalCycle, nullptr);
    lv_obj_center(MakeText(ivbtn, ivbuf, ui_theme::Accent(), TextSize::kSmall, true));

    char winbuf[40];
    std::snprintf(winbuf, sizeof(winbuf), "时段：%02d:%02d~%02d:%02d", w.start_hour, w.start_minute,
                  w.end_hour, w.end_minute);
    lv_obj_t* winbtn = MakeRect(cfg, 206, 34, ui_theme::BgCardInset(), LV_RADIUS_CIRCLE);
    lv_obj_set_pos(winbtn, 224, 50);
    EnableClick(winbtn, OnWaterWindowCycle, nullptr);
    lv_obj_center(MakeText(winbtn, winbuf, ui_theme::TextPrimary(), TextSize::kSmall, true));
    y += 104;

    /* 今日确认时间明细 */
    lv_obj_t* logc = MakeCard(g_routine_content, kW, 74, ui_theme::kRadiusCard);
    lv_obj_set_pos(logc, 0, y);
    std::string log_txt = "今日确认时间：";
    if (w.confirm_times.empty()) {
        log_txt += "暂无记录";
    } else {
        for (size_t i = 0; i < w.confirm_times.size(); ++i) {
            if (i > 0) {
                log_txt += " · ";
            }
            log_txt += w.confirm_times[i];
        }
    }
    lv_obj_t* ll =
        MakeText(logc, log_txt.c_str(), ui_theme::TextSecondary(), TextSize::kSmall, false);
    lv_obj_set_width(ll, kW - 28);
    lv_label_set_long_mode(ll, LV_LABEL_LONG_WRAP);
    lv_obj_set_pos(ll, 14, 14);
}

void CreateRoutinePage(lv_obj_t* parent) {
    AddBackground(parent);
    CreateStatusBar(parent);
    CreateHeader(parent, "日常提醒");

    constexpr int kCardX = ui_theme::kPagePadX;
    constexpr int kCardW = ui_theme::kScreenW - kCardX * 2; /* 444 */

    /* 3 个顶部切换页签：事项 / 上学准备 / 喝水 */
    static const char* kTabs[3] = {"日常事项", "上学准备", "喝水提醒"};
    for (int i = 0; i < 3; ++i) {
        constexpr int tw = 142;
        lv_obj_t* tb = MakeRect(parent, tw, 32, ui_theme::BgCardInset(), LV_RADIUS_CIRCLE);
        lv_obj_set_style_border_width(tb, 1, 0);
        lv_obj_set_style_border_color(tb, ui_theme::BorderCard(), 0);
        lv_obj_set_style_border_opa(tb, LV_OPA_COVER, 0);
        lv_obj_set_pos(tb, kCardX + i * (tw + 9), 88);
        EnableClick(tb, OnRoutineTabClick, reinterpret_cast<void*>(static_cast<intptr_t>(i)));
        lv_obj_center(MakeText(tb, kTabs[i], ui_theme::TextPrimary(), TextSize::kSmall, true));
        g_routine_tab_btns[i] = tb;
    }

    /* 主滚动内容区（必须开启 CLICKABLE + SCROLLABLE + MOMENTUM，且阻断垂直滚链与手势冒泡，
     * 才能在触摸屏任意位置上下顺滑滚动「日常事项 / 上学准备 / 喝水提醒」全部内容） */
    g_routine_content = lv_obj_create(parent);
    Reset(g_routine_content);
    lv_obj_set_pos(g_routine_content, kCardX, 128);
    lv_obj_set_size(g_routine_content, kCardW, 276);
    lv_obj_add_flag(g_routine_content, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(g_routine_content, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(g_routine_content, LV_OBJ_FLAG_SCROLL_MOMENTUM);
    lv_obj_clear_flag(g_routine_content, LV_OBJ_FLAG_SCROLL_CHAIN_VER);
    lv_obj_clear_flag(g_routine_content, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_set_scroll_dir(g_routine_content, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(g_routine_content, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_style_pad_bottom(g_routine_content, 28, 0);

    /* 底部操作栏（仅日常事项页签显示，底角安全内缩） */
    g_routine_bottom_bar = lv_obj_create(parent);
    Reset(g_routine_bottom_bar);
    lv_obj_set_pos(g_routine_bottom_bar, 24, 412);
    lv_obj_set_size(g_routine_bottom_bar, 432, 48);

    lv_obj_t* b_tpl = MakePrimaryButton(g_routine_bottom_bar, 210, 44, "+ 模板添加",
                                        OnRoutineOpenPresets, nullptr, ui_theme::kRadiusPill);
    lv_obj_set_pos(b_tpl, 0, 0);
    lv_obj_t* b_cus = MakeGhostButton(g_routine_bottom_bar, 210, 44, "+ 自定义",
                                      OnRoutineOpenCustom, nullptr, ui_theme::kRadiusPill);
    lv_obj_set_pos(b_cus, 222, 0);

    /* 12 预置模板弹层（3列×4行） */
    g_routine_preset_modal = MakeRect(parent, 480, 480, ui_theme::ModalScrim(), 0, 125);
    lv_obj_set_pos(g_routine_preset_modal, 0, 0);
    EnableClick(g_routine_preset_modal, OnRoutineModalClose, nullptr);

    lv_obj_t* pcard = MakeCard(g_routine_preset_modal, 424, 384, ui_theme::kRadiusHero);
    lv_obj_center(pcard);
    EnableClick(pcard, nullptr);
    lv_obj_clear_flag(pcard, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_set_pos(
        MakeText(pcard, "选择日常提醒模板", ui_theme::TextPrimary(), TextSize::kBody, false), 20,
        16);

    const auto& presets = routine::RoutineApp::Presets();
    for (size_t i = 0; i < presets.size(); ++i) {
        const int col = static_cast<int>(i % 3);
        const int row = static_cast<int>(i / 3);
        lv_obj_t* btn = MakeRect(pcard, 122, 58, ui_theme::BgCardInset(), 12);
        lv_obj_set_style_border_width(btn, 1, 0);
        lv_obj_set_style_border_color(btn, ui_theme::BorderCard(), 0);
        lv_obj_set_style_border_opa(btn, LV_OPA_COVER, 0);
        lv_obj_set_pos(btn, 18 + col * 132, 52 + row * 66);
        EnableClick(btn, OnRoutinePresetPick, reinterpret_cast<void*>(static_cast<intptr_t>(i)));
        lv_obj_t* nl =
            MakeText(btn, presets[i].name, ui_theme::TextPrimary(), TextSize::kBody, true);
        lv_obj_align(nl, LV_ALIGN_TOP_MID, 0, 8);
        char tbuf[8];
        std::snprintf(tbuf, sizeof(tbuf), "%02d:%02d", presets[i].default_hour,
                      presets[i].default_minute);
        lv_obj_t* tl = MakeText(btn, tbuf, ui_theme::TextSecondary(), TextSize::kSmall, true);
        lv_obj_align(tl, LV_ALIGN_BOTTOM_MID, 0, -6);
    }
    lv_obj_t* pclose = MakeGhostButton(pcard, 388, 38, "关闭", OnRoutineModalClose, nullptr,
                                       ui_theme::kRadiusPill);
    lv_obj_set_pos(pclose, 18, 326);
    lv_obj_add_flag(g_routine_preset_modal, LV_OBJ_FLAG_HIDDEN);

    /* 新建/编辑日常提醒弹层 */
    g_routine_edit_modal = MakeRect(parent, 480, 480, ui_theme::ModalScrim(), 0, 125);
    lv_obj_set_pos(g_routine_edit_modal, 0, 0);
    EnableClick(g_routine_edit_modal, OnRoutineModalClose, nullptr);

    lv_obj_t* ecard = MakeCard(g_routine_edit_modal, 420, 356, ui_theme::kRadiusHero);
    lv_obj_center(ecard);
    EnableClick(ecard, nullptr);
    lv_obj_clear_flag(ecard, LV_OBJ_FLAG_EVENT_BUBBLE);

    g_routine_edit_title =
        MakeText(ecard, "新建日常提醒", ui_theme::TextPrimary(), TextSize::kBody, false);
    lv_obj_set_pos(g_routine_edit_title, 20, 16);

    lv_obj_t* name_btn = MakeRect(ecard, 380, 40, ui_theme::BgCardInset(), 12);
    lv_obj_set_pos(name_btn, 20, 50);
    EnableClick(name_btn, OnRoutineEditNameCycle, nullptr);
    g_routine_edit_name_lbl =
        MakeText(name_btn, "起床", ui_theme::TextPrimary(), TextSize::kBody, false);
    lv_obj_align(g_routine_edit_name_lbl, LV_ALIGN_LEFT_MID, 14, 0);
    lv_obj_align(MakeText(name_btn, "点我切换事项 >", ui_theme::Accent(), TextSize::kSmall, false),
                 LV_ALIGN_RIGHT_MID, -12, 0);

    lv_obj_set_pos(
        MakeStepButton(ecard, "-", OnRoutineEditStepH, reinterpret_cast<void*>(-1), 44, 42), 20,
        102);
    g_routine_edit_h_lbl = MakeDigits(ecard, "08", ui_theme::TextPrimary(), 28);
    lv_obj_set_pos(g_routine_edit_h_lbl, 80, 108);
    lv_obj_set_pos(
        MakeStepButton(ecard, "+", OnRoutineEditStepH, reinterpret_cast<void*>(1), 44, 42), 146,
        102);
    lv_obj_set_pos(MakeDigits(ecard, ":", ui_theme::TextSecondary(), 28), 202, 106);
    lv_obj_set_pos(
        MakeStepButton(ecard, "-", OnRoutineEditStepM, reinterpret_cast<void*>(-5), 44, 42), 224,
        102);
    g_routine_edit_m_lbl = MakeDigits(ecard, "00", ui_theme::TextPrimary(), 28);
    lv_obj_set_pos(g_routine_edit_m_lbl, 286, 108);
    lv_obj_set_pos(
        MakeStepButton(ecard, "+", OnRoutineEditStepM, reinterpret_cast<void*>(5), 44, 42), 356,
        102);

    auto make_opt_pill = [](lv_obj_t* p, int x, int y, int w, lv_event_cb_t cb) {
        lv_obj_t* b = MakeRect(p, w, 36, ui_theme::BgCardInset(), LV_RADIUS_CIRCLE);
        lv_obj_set_pos(b, x, y);
        EnableClick(b, cb, nullptr);
        lv_obj_t* l = MakeText(b, "", ui_theme::TextPrimary(), TextSize::kSmall, true);
        lv_obj_center(l);
        return l;
    };
    g_routine_edit_rep_lbl = make_opt_pill(ecard, 20, 158, 380, OnRoutineEditRepCycle);
    g_routine_edit_adv_lbl = make_opt_pill(ecard, 20, 204, 184, OnRoutineEditAdvCycle);
    g_routine_edit_int_lbl = make_opt_pill(ecard, 216, 204, 184, OnRoutineEditIntCycle);

    lv_obj_set_pos(MakeGhostButton(ecard, 184, 42, "取消", OnRoutineModalClose, nullptr,
                                   ui_theme::kRadiusPill),
                   20, 294);
    lv_obj_set_pos(MakePrimaryButton(ecard, 184, 42, "保存", OnRoutineEditSave, nullptr,
                                     ui_theme::kRadiusPill),
                   216, 294);
    lv_obj_add_flag(g_routine_edit_modal, LV_OBJ_FLAG_HIDDEN);

    /* 安静时段编辑弹层 */
    g_routine_quiet_modal = MakeRect(parent, 480, 480, ui_theme::ModalScrim(), 0, 125);
    lv_obj_set_pos(g_routine_quiet_modal, 0, 0);
    EnableClick(g_routine_quiet_modal, OnRoutineModalClose, nullptr);

    lv_obj_t* qcard = MakeCard(g_routine_quiet_modal, 404, 256, ui_theme::kRadiusHero);
    lv_obj_center(qcard);
    EnableClick(qcard, nullptr);
    lv_obj_clear_flag(qcard, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_set_pos(MakeText(qcard, "安静时段设置（期间不打扰）", ui_theme::TextPrimary(),
                            TextSize::kBody, false),
                   20, 16);
    g_routine_quiet_lbl = MakeText(qcard, "", ui_theme::Accent(), TextSize::kBody, true);
    lv_obj_align(g_routine_quiet_lbl, LV_ALIGN_TOP_MID, 0, 56);

    lv_obj_set_pos(
        MakeGhostButton(qcard, 114, 36, "开/关", OnQuietToggle, nullptr, LV_RADIUS_CIRCLE), 20,
        100);
    lv_obj_set_pos(
        MakeStepButton(qcard, "开始-30", OnQuietStartStep, reinterpret_cast<void*>(-30), 114, 36),
        145, 100);
    lv_obj_set_pos(
        MakeStepButton(qcard, "开始+30", OnQuietStartStep, reinterpret_cast<void*>(30), 114, 36),
        270, 100);
    lv_obj_set_pos(
        MakeStepButton(qcard, "结束-30", OnQuietEndStep, reinterpret_cast<void*>(-30), 176, 36), 20,
        146);
    lv_obj_set_pos(
        MakeStepButton(qcard, "结束+30", OnQuietEndStep, reinterpret_cast<void*>(30), 176, 36), 208,
        146);
    lv_obj_set_pos(
        MakeGhostButton(qcard, 176, 40, "取消", OnRoutineModalClose, nullptr, LV_RADIUS_CIRCLE), 20,
        198);
    lv_obj_set_pos(
        MakePrimaryButton(qcard, 176, 40, "保存", OnQuietSave, nullptr, LV_RADIUS_CIRCLE), 208,
        198);
    lv_obj_add_flag(g_routine_quiet_modal, LV_OBJ_FLAG_HIDDEN);

    /* 上学准备单步时间编辑弹层 */
    g_routine_school_modal = MakeRect(parent, 480, 480, ui_theme::ModalScrim(), 0, 125);
    lv_obj_set_pos(g_routine_school_modal, 0, 0);
    EnableClick(g_routine_school_modal, OnRoutineModalClose, nullptr);

    lv_obj_t* scard = MakeCard(g_routine_school_modal, 396, 224, ui_theme::kRadiusHero);
    lv_obj_center(scard);
    EnableClick(scard, nullptr);
    lv_obj_clear_flag(scard, LV_OBJ_FLAG_EVENT_BUBBLE);
    g_routine_school_name_lbl =
        MakeText(scard, "调整时间", ui_theme::TextPrimary(), TextSize::kBody, false);
    lv_obj_set_pos(g_routine_school_name_lbl, 20, 18);

    lv_obj_set_pos(MakeStepButton(scard, "-", OnSchoolEditH, reinterpret_cast<void*>(-1), 44, 42),
                   20, 68);
    g_routine_school_h_lbl = MakeDigits(scard, "07", ui_theme::TextPrimary(), 28);
    lv_obj_set_pos(g_routine_school_h_lbl, 78, 74);
    lv_obj_set_pos(MakeStepButton(scard, "+", OnSchoolEditH, reinterpret_cast<void*>(1), 44, 42),
                   138, 68);
    lv_obj_set_pos(MakeDigits(scard, ":", ui_theme::TextSecondary(), 28), 192, 72);
    lv_obj_set_pos(MakeStepButton(scard, "-", OnSchoolEditM, reinterpret_cast<void*>(-5), 44, 42),
                   212, 68);
    g_routine_school_m_lbl = MakeDigits(scard, "00", ui_theme::TextPrimary(), 28);
    lv_obj_set_pos(g_routine_school_m_lbl, 270, 74);
    lv_obj_set_pos(MakeStepButton(scard, "+", OnSchoolEditM, reinterpret_cast<void*>(5), 44, 42),
                   332, 68);

    lv_obj_set_pos(
        MakeGhostButton(scard, 172, 42, "取消", OnRoutineModalClose, nullptr, LV_RADIUS_CIRCLE), 20,
        158);
    lv_obj_set_pos(
        MakePrimaryButton(scard, 172, 42, "保存", OnSchoolEditSave, nullptr, LV_RADIUS_CIRCLE), 204,
        158);
    lv_obj_add_flag(g_routine_school_modal, LV_OBJ_FLAG_HIDDEN);

#ifndef ESP_PLATFORM
    if (const char* rt = std::getenv("XZS_ROUTINE_TAB"); rt != nullptr && rt[0] != '\0') {
        const int tv = std::atoi(rt);
        if (tv >= 0 && tv <= 2) {
            g_routine_tab = tv;
        }
    }
#endif
    RoutineRender();
}

/* ================= 跨页温柔日常提醒弹层（知道啦 / 稍后提醒 / 完成了 / 今天跳过） =================
 */
void OnRoutinePromptAck(lv_event_t*) {
    routine::RoutineApp::GetInstance().RespondAck();
    music::MusicApp::Get().EndDuck();
    if (g_routine_prompt_modal != nullptr && lv_obj_is_valid(g_routine_prompt_modal)) {
        lv_obj_add_flag(g_routine_prompt_modal, LV_OBJ_FLAG_HIDDEN);
    }
}

void OnRoutinePromptSnooze(lv_event_t*) {
    routine::RoutineApp::GetInstance().RespondSnooze(5);
    music::MusicApp::Get().EndDuck();
    if (g_routine_prompt_modal != nullptr && lv_obj_is_valid(g_routine_prompt_modal)) {
        lv_obj_add_flag(g_routine_prompt_modal, LV_OBJ_FLAG_HIDDEN);
    }
}

void OnRoutinePromptDone(lv_event_t*) {
    routine::RoutineApp::GetInstance().RespondDone();
    music::MusicApp::Get().EndDuck();
    if (g_routine_prompt_modal != nullptr && lv_obj_is_valid(g_routine_prompt_modal)) {
        lv_obj_add_flag(g_routine_prompt_modal, LV_OBJ_FLAG_HIDDEN);
    }
    RoutineRender();
}

void OnRoutinePromptSkip(lv_event_t*) {
    routine::RoutineApp::GetInstance().RespondSkipToday();
    music::MusicApp::Get().EndDuck();
    if (g_routine_prompt_modal != nullptr && lv_obj_is_valid(g_routine_prompt_modal)) {
        lv_obj_add_flag(g_routine_prompt_modal, LV_OBJ_FLAG_HIDDEN);
    }
    RoutineRender();
}

void EnsureRoutinePromptModal() {
    if (g_routine_prompt_modal != nullptr && lv_obj_is_valid(g_routine_prompt_modal)) {
        return;
    }
    lv_obj_t* host = UiManager::GetInstance().OverlayLayer();
    if (host == nullptr || !lv_obj_is_valid(host)) {
        return;
    }
    g_routine_prompt_modal = MakeRect(host, 480, 480, ui_theme::ModalScrim(), 0, 130);
    lv_obj_set_pos(g_routine_prompt_modal, 0, 0);

    lv_obj_t* card = MakeCard(g_routine_prompt_modal, 408, 292, ui_theme::kRadiusHero);
    lv_obj_center(card);

    lv_obj_t* ic_box = MakeRect(card, 48, 48, ui_theme::AccentSoft(), LV_RADIUS_CIRCLE);
    lv_obj_align(ic_box, LV_ALIGN_TOP_MID, 0, 16);
    lv_obj_center(MakeIcon20(ic_box, MATERIAL_SYMBOLS_NOTIFICATIONS, ui_theme::Accent()));

    g_routine_prompt_title =
        MakeText(card, "温柔提醒", ui_theme::TextPrimary(), TextSize::kTitle, true);
    lv_obj_set_width(g_routine_prompt_title, 368);
    lv_obj_set_style_text_align(g_routine_prompt_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(g_routine_prompt_title, LV_LABEL_LONG_DOT);
    lv_obj_align(g_routine_prompt_title, LV_ALIGN_TOP_MID, 0, 72);

    g_routine_prompt_detail = MakeText(card, "", ui_theme::TextSecondary(), TextSize::kBody, true);
    lv_obj_set_width(g_routine_prompt_detail, 368);
    lv_obj_set_style_text_align(g_routine_prompt_detail, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(g_routine_prompt_detail, LV_LABEL_LONG_WRAP);
    lv_obj_align(g_routine_prompt_detail, LV_ALIGN_TOP_MID, 0, 108);

    /* 4 个大胶囊按钮（2×2），触控舒适清晰 */
    lv_obj_t* b_done = MakePrimaryButton(card, 178, 44, "完成了", OnRoutinePromptDone, nullptr,
                                         ui_theme::kRadiusPill);
    lv_obj_set_pos(b_done, 20, 174);
    g_routine_prompt_done_lbl = lv_obj_get_child(b_done, 0);

    g_routine_prompt_ack_btn = MakeGhostButton(card, 178, 44, "知道啦", OnRoutinePromptAck, nullptr,
                                               ui_theme::kRadiusPill);
    lv_obj_set_pos(g_routine_prompt_ack_btn, 210, 174);

    lv_obj_t* b_snz = MakeGhostButton(card, 178, 44, "稍后提醒", OnRoutinePromptSnooze, nullptr,
                                      ui_theme::kRadiusPill);
    lv_obj_set_pos(b_snz, 20, 228);

    lv_obj_t* b_skip = MakeGhostButton(card, 178, 44, "今天跳过", OnRoutinePromptSkip, nullptr,
                                       ui_theme::kRadiusPill);
    lv_obj_set_pos(b_skip, 210, 228);

    lv_obj_add_flag(g_routine_prompt_modal, LV_OBJ_FLAG_HIDDEN);
}

void SyncRoutineModal() {
    auto& r = routine::RoutineApp::GetInstance();
    if (!r.HasActivePrompt()) {
        if (g_routine_prompt_modal != nullptr && lv_obj_is_valid(g_routine_prompt_modal)) {
            lv_obj_add_flag(g_routine_prompt_modal, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }
    EnsureRoutinePromptModal();
    if (g_routine_prompt_modal == nullptr || !lv_obj_is_valid(g_routine_prompt_modal)) {
        return;
    }
    const auto p = r.CurrentPrompt();
    SetLabelIfChanged(g_routine_prompt_title, p.title.c_str());
    SetLabelIfChanged(g_routine_prompt_detail, p.detail.c_str());
    SetLabelIfChanged(g_routine_prompt_done_lbl,
                      p.kind == routine::TriggerKind::kWater ? "喝好了" : "完成了");
    lv_obj_clear_flag(g_routine_prompt_modal, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(g_routine_prompt_modal);
}

void InstallRoutineHandler() {
#ifdef ESP_PLATFORM
    routine::RoutineApp::GetInstance().SetPromptHandler([](const routine::ActivePrompt& p) {
        const std::string title = p.title;
        const std::string detail = p.detail;
        Application::GetInstance().Schedule([title, detail]() {
            music::MusicApp::Get().DuckForAlert(8000);
            if (auto* backlight = Board::GetInstance().GetBacklight(); backlight != nullptr) {
                backlight->RestoreBrightness();
            }
            /* 离线也保证本地柔和提示音与弹窗；联网时同步唤醒小智温柔语音提醒 */
            Application::GetInstance().Alert(title.c_str(), detail.c_str(), "neutral",
                                             Lang::Sounds::OGG_POPUP);
            if (WifiManager::GetInstance().IsConnected()) {
                Application::GetInstance().PromptVoice("日常提醒到了", true);
            }
        });
    });
#endif
}

/* ================= 计时模式重力手势 ================= */
/* 四个重力方向（界面 0/90/180/270 度）分别对应可配置的倒计时时长
 * （NVS ui/gt_dir0..3，分钟，默认值见设置区 kDefaultGravityTimerMin），
 * 计时器页可见时：旋转到某个方向自动设置并开始倒计时；
 * 正面朝上平放暂停运行中的倒计时，正面朝下平放取消计时；
 * 正面朝下取消后的直立/转向不再自动开始计时，需先正面朝上再直立才会重新启用。 */
std::atomic<int> g_gravity_pending_quadrant{-1};
std::atomic<int> g_gravity_pending_flat{0}; /* 1=正面朝上，-1=正面朝下，0=无 */
std::atomic<int> g_gravity_pending_upright{-1}; /* 平放后重新直立的朝向 0..3，-1=无 */
std::atomic<bool> g_gravity_async_scheduled{false};

bool IsGravityTimerPageActive() {
    const UiManager& ui = UiManager::GetInstance();
    return ui.IsPageVisible() && ui.CurrentPageId() == "timer";
}

/* 读取某个重力方向（0..3）的预设时长（秒）：NVS ui/gt_dirN 单位分钟，默认 5/10/20/40。 */
int GravityTimerSeconds(int quadrant) {
    const int q = quadrant & 3;
    char key[16];
    std::snprintf(key, sizeof(key), "gt_dir%d", q);
#ifdef ESP_PLATFORM
    Settings settings("ui", false);
    const int minutes = settings.GetInt(key, kDefaultGravityTimerMin[q]);
#else
    const int minutes = kDefaultGravityTimerMin[q];
#endif
    return std::clamp(minutes, 1, 24 * 60) * 60;
}

void ApplyGravityTimerQuadrant(int quadrant) {
    if (!IsGravityTimerPageActive()) {
        return;
    }
    const int q = quadrant & 3;
    if (g_gravity_suppress_start.load(std::memory_order_acquire)) {
        ESP_LOGI(kTag, "Gravity timer start suppressed until face-up re-arms");
        return;
    }
    TimerApp& timer = TimerApp::GetInstance();
    if (timer.Get().reminding) {
        music::MusicApp::Get().EndDuck();
    }
    const int seconds = GravityTimerSeconds(q);
    timer.Start(seconds);
    ESP_LOGI(kTag, "Gravity timer: %d deg -> %d min", q * 90, seconds / 60);
    g_timer_seen_rev = 0xFFFFFFFFu;
    TimerRender();
}

void ApplyGravityFlatGesture(int face_up) {
    if (!IsGravityTimerPageActive()) {
        return;
    }
    TimerApp& timer = TimerApp::GetInstance();
    const TimerApp::Snapshot snapshot = timer.Get();
    if (face_up) {
        /* 正面朝上：重新启用重力开始计时（并继续后面的暂停逻辑） */
        g_gravity_suppress_start.store(false, std::memory_order_release);
        /* 仅在倒计时正在运行时暂停，已暂停/空闲不处理 */
        if (!snapshot.running || !timer.Pause()) {
            return;
        }
        ESP_LOGI(kTag, "Gravity flat face-up: timer paused");
    } else {
        /* 正面朝下：取消计时（运行中/已暂停/到点提醒中均取消），
         * 并抑制随后的直立/转向自动开始计时，直到再次正面朝上。 */
        g_gravity_suppress_start.store(true, std::memory_order_release);
        if (!snapshot.running && !snapshot.active && !snapshot.finished && !snapshot.reminding) {
            return;
        }
        if (snapshot.reminding) {
            timer.AcknowledgeReminder();
            music::MusicApp::Get().EndDuck();
            /* 本端已取消计时器：丢弃挂起的到点语音提醒并断开云端对话 */
            Application::GetInstance().EndVoiceSession();
        } else {
            timer.Stop();
        }
        ESP_LOGI(kTag, "Gravity flat face-down: timer cancelled");
    }
    g_timer_seen_rev = 0xFFFFFFFFu;
    TimerRender();
}

void ApplyGravityUpright(int quadrant) {
    if (!IsGravityTimerPageActive()) {
        return;
    }
    TimerApp& timer = TimerApp::GetInstance();
    const TimerApp::Snapshot snapshot = timer.Get();
    if (snapshot.running) {
        return;
    }
    if (snapshot.active && !snapshot.reminding && !snapshot.finished &&
        snapshot.remaining_seconds > 0) {
        /* 暂停后再直立：继续剩余倒计时 */
        if (timer.Resume()) {
            ESP_LOGI(kTag, "Gravity upright: timer resumed");
            g_timer_seen_rev = 0xFFFFFFFFu;
            TimerRender();
        }
        return;
    }
    /* 空闲 / 已取消 / 到点状态：按当前直立方向设置并开始倒计时 */
    ApplyGravityTimerQuadrant(quadrant);
}

void ProcessPendingGravityEvents() {
    g_gravity_async_scheduled.store(false, std::memory_order_release);
    /* 先处理“平放后直立”，再处理朝向变化：若直立到新方向，随后的朝向事件会切到该方向预设。 */
    const int upright = g_gravity_pending_upright.exchange(-1, std::memory_order_acq_rel);
    if (upright >= 0) {
        ApplyGravityUpright(upright);
    }
    const int quadrant = g_gravity_pending_quadrant.exchange(-1, std::memory_order_acq_rel);
    if (quadrant >= 0) {
        ApplyGravityTimerQuadrant(quadrant);
    }
    const int flat = g_gravity_pending_flat.exchange(0, std::memory_order_acq_rel);
    if (flat != 0) {
        ApplyGravityFlatGesture(flat > 0 ? 1 : 0);
    }
}

void AsyncApplyGravityEvents(void*) { ProcessPendingGravityEvents(); }

void ScheduleGravityEventProcessing() {
#ifdef ESP_PLATFORM
    if (Display* display = Board::GetInstance().GetDisplay(); display != nullptr) {
        DisplayLockGuard lock(display);
        if (lock && !g_gravity_async_scheduled.exchange(true, std::memory_order_acq_rel)) {
            lv_async_call(AsyncApplyGravityEvents, nullptr);
        }
    }
#endif
}

/* ================= 统一业务心跳（500ms） ================= */
std::atomic<bool> g_theme_external_refresh{false};
std::atomic<bool> g_screen_sleeping{false};
std::atomic<bool> g_ui_force_refresh{false};
void TriggerThemeRebuild();

void AppTick(lv_timer_t*) {
    if (g_theme_external_refresh.exchange(false, std::memory_order_acq_rel)) {
        TriggerThemeRebuild();
    }
    ProcessPendingGravityEvents();
    static uint32_t s_tick_count = 0;
    ++s_tick_count;

    const bool screen_sleeping = g_screen_sleeping.load(std::memory_order_acquire);
    const bool force_refresh = g_ui_force_refresh.exchange(false, std::memory_order_acq_rel);
    const bool screen_on = !screen_sleeping || force_refresh;

    if (screen_on) {
        RefreshClocks(force_refresh);
    }

    /* 每 1 秒采样一次设备状态；息屏时降到每 10 秒一次以减少电池 I2C 读取，
     * 亮屏瞬间强制刷新一次，避免状态栏与当前页停留在息屏前的旧值。 */
    static LiveDeviceInfo s_cached_info;
    if (force_refresh || (s_tick_count % 2 == 1 &&
                          (screen_on || s_tick_count % 20 == 1))) {
        s_cached_info = QueryDeviceInfo();
        if (screen_on) {
            RefreshStatusBars(s_cached_info);
        }
    }

    /* 闹钟/日常提醒/天气引擎的计时不受息屏影响，继续按真实时间推进。 */
    AlarmApp& alarm = AlarmApp::GetInstance();
    alarm.Tick();
    if (screen_on && alarm.Revision() != g_alarm_revision) {
        AlarmRender();
    }

    routine::RoutineApp& routine_app = routine::RoutineApp::GetInstance();
    if (s_tick_count % 2 == 0) {
        routine_app.Tick();
    }

    WeatherApp& weather = WeatherApp::GetInstance();
    weather.Tick();
    const UiManager& ui = UiManager::GetInstance();
    const bool visible = ui.IsPageVisible();
    const std::string page = ui.CurrentPageId();

    const int left = weather.SecondsUntilLocalReturn();
    if (screen_on && (weather.Revision() != g_weather_revision ||
                      (visible && page == "weather" && left != g_weather_return_seconds))) {
        WeatherRender();
    }
    /* 天气自动新鲜度检查降频到每 10 秒一次，避免 500ms 空跑 */
    if (screen_on && s_tick_count % 20 == 2) {
        weather.RequestRefresh(false);
    }
    /* 息屏期间跳过所有屏幕重绘，仅保留后台业务引擎心跳。 */
    if (!screen_on) {
        return;
    }

    if (visible && page == "home") {
        RefreshHomeLiveState(s_cached_info);
    } else if (visible && page == "timer") {
        TimerRender();
    } else if (visible && page == "ideabox") {
        if (ideabox::IdeaBoxApp::GetInstance().Revision() != g_idea_seen_rev) {
            IdeaBoxRender();
        } else {
            IdeaBoxSyncLiveAi(s_cached_info);
        }
    } else if (visible && page == "routine") {
        if (routine_app.Revision() != g_routine_seen_rev) {
            RoutineRender();
        }
    } else if (visible && page == "hanzi" && g_hanzi_board != nullptr &&
               lv_obj_is_valid(g_hanzi_board)) {
        hanzi::Lesson& lesson = hanzi::Lesson::Get();
        const unsigned online_rev = hanzi::OnlineRevision();
        const unsigned dict_rev = hanzi::DictRevision();
        if (online_rev != g_hanzi_online_revision || dict_rev != g_hanzi_dict_revision) {
            g_hanzi_online_revision = online_rev;
            g_hanzi_dict_revision = dict_rev;
            lesson.RefreshOnline();
        }
        if (lesson.Revision() != g_hanzi_seen_revision) {
            HanziSync();
        }
    } else if (visible && page == "music" && g_music_list != nullptr &&
               lv_obj_is_valid(g_music_list)) {
        if (Music().Revision() != g_music_seen_revision) {
            MusicRender();
        }
    } else if (visible && page == "ai") {
        AiDrainChatQueue();
        AiUpdateStatus(s_cached_info);
    } else if (visible && page == "settings" && s_tick_count % 4 == 0) {
        RefreshSettingsLive();
    }

    SyncRingModal();
    SyncRoutineModal();
}

void InstallAlarmHandler() {
#ifdef ESP_PLATFORM
    AlarmApp::GetInstance().SetFireHandler([](const AlarmApp::Alarm& alarm) {
        const std::string message = AlarmApp::Format(alarm);
        Application::GetInstance().Schedule([message]() {
            music::MusicApp::Get().DuckForAlert(10000);
            if (auto* backlight = Board::GetInstance().GetBacklight(); backlight != nullptr) {
                backlight->RestoreBrightness();
            }
            Application::GetInstance().Alert("闹钟", message.c_str(), "neutral",
                                             Lang::Sounds::OGG_VIBRATION);
            // 云端 listen/detect 仅接受唤醒词级别的短文本，触发后由大模型调
            // self.alarm.manage(action=status) 获取响铃详情并语音提醒用户。
            Application::GetInstance().PromptVoice("闹钟响了", true);
        });
    });
#endif
}

void InstallTimerHandler() {
#ifdef ESP_PLATFORM
    auto& app = Application::GetInstance();
    TimerApp::GetInstance().SetFinishHandler([&app]() {
        app.Schedule([]() {
            music::MusicApp::Get().DuckForAlert(5000);
            Application::GetInstance().Alert("计时器", "倒计时已结束", "neutral");
            /* 倒计时结束本地合成“滴滴滴”提示音，离线也响 */
            Application::GetInstance().GetAudioService().PlayBeep(3);
        });
    });
    TimerApp::GetInstance().SetReminderHandler([&app](const std::string& text, int count) {
        app.Schedule([count, text]() {
            music::MusicApp::Get().DuckForAlert(8000);
            char status[32];
            if (count <= 1) {
                std::snprintf(status, sizeof(status), "计时结束");
            } else {
                std::snprintf(status, sizeof(status), "超时 %d 分", count - 1);
            }
            Application::GetInstance().Alert(status, text.c_str(), "neutral");
            /* 闹钟“滴滴滴”持续循环响，直到用户关闭计时器/停止提醒（取消提醒时停止） */
            Application::GetInstance().GetAudioService().StartAlarmBeep();
            Application::GetInstance().PromptVoice(count <= 1 ? "计时器到了" : "计时器超时了",
                                                   false);
        });
    });
#endif
}

/* ================= 实时主题切换与安全重建 ================= */
bool g_theme_rebuild_pending = false;

void ResetAllWidgetPointersForTheme() {
    StopHomeOrbAnim();
    if (g_hanzi_timer != nullptr) {
        lv_timer_pause(g_hanzi_timer);
    }
    delete g_hanzi_canvas;
    g_hanzi_canvas = nullptr;
    g_hanzi_touch_active = false;

    if (g_vol_modal != nullptr && lv_obj_is_valid(g_vol_modal)) {
        lv_obj_delete(g_vol_modal);
    }
    g_vol_modal = nullptr;
    g_vol_digits = nullptr;
    g_vol_bar = nullptr;

    if (g_ring_modal != nullptr && lv_obj_is_valid(g_ring_modal)) {
        lv_obj_delete(g_ring_modal);
    }
    g_ring_modal = nullptr;
    g_ring_title = nullptr;
    g_ring_detail = nullptr;
    g_ring_primary_label = nullptr;
    g_ring_secondary_label = nullptr;

    if (g_routine_prompt_modal != nullptr && lv_obj_is_valid(g_routine_prompt_modal)) {
        lv_obj_delete(g_routine_prompt_modal);
    }
    g_routine_prompt_modal = nullptr;
    g_routine_prompt_title = nullptr;
    g_routine_prompt_detail = nullptr;
    g_routine_prompt_done_lbl = nullptr;
    g_routine_prompt_ack_btn = nullptr;

    if (g_home_peek_timer != nullptr) {
        lv_timer_delete(g_home_peek_timer);
        g_home_peek_timer = nullptr;
    }

    g_status_bar_count = 0;
    for (auto& s : g_status_bars) {
        s = StatusBarSlot{};
    }
    g_clock_count = 0;
    for (auto& c : g_clocks) {
        c = ClockEntry{};
    }

    g_home_orb = nullptr;
    g_home_ring = nullptr;
    g_home_online_stamp = nullptr;
    g_home_online_label = nullptr;
    g_home_ai_title = nullptr;
    g_home_ai_stamp = nullptr;
    g_home_ai_stamp_label = nullptr;
    g_home_weather_city = nullptr;
    g_home_weather_temp = nullptr;
    g_home_weather_desc = nullptr;
    g_home_weather_icon = nullptr;
    g_home_badge_timer = nullptr;
    g_home_badge_alarm = nullptr;
    g_home_badge_music = nullptr;
    g_home_badge_routine = nullptr;
    g_home_pager = nullptr;
    g_home_tile_tap = HomeTileTapState{};
    for (int i = 0; i < kHomePageCount; ++i) {
        g_home_dot[i] = nullptr;
    }

    g_ai_log = nullptr;
    g_ai_pill = nullptr;
    g_ai_pill_label = nullptr;
    g_ai_mic_btn = nullptr;
    g_ai_mic_icon = nullptr;

    for (int i = 0; i < kTimerSegCount; ++i) {
        g_timer_segs[i] = nullptr;
        g_timer_seg_state[i] = 0;
        g_timer_seg_q[i] = 0;
    }
    g_timer_digits = nullptr;
    g_timer_state_pill = nullptr;
    g_timer_state = nullptr;
    g_timer_task = nullptr;
    g_timer_toggle = nullptr;
    g_timer_reset_label = nullptr;
    g_timer_presets = nullptr;
    for (int i = 0; i < kPresetCount; ++i) {
        g_preset_cards[i] = nullptr;
        g_preset_labels[i] = nullptr;
    }
    g_timer_seen_rev = 0xFFFFFFFFu;

    g_alarm_list = nullptr;
    g_alarm_empty = nullptr;
    g_alarm_editor = nullptr;
    g_alarm_edit_hour_lbl = nullptr;
    g_alarm_edit_min_lbl = nullptr;
    g_alarm_edit_label_lbl = nullptr;
    g_alarm_edit_title = nullptr;
    for (int i = 0; i < 3; ++i) {
        g_alarm_repeat_btns[i] = nullptr;
        g_alarm_repeat_labels[i] = nullptr;
    }
    g_alarm_revision = 0xFFFFFFFFu;

    g_weather_temp = nullptr;
    g_weather_desc = nullptr;
    g_weather_place = nullptr;
    g_weather_icon = nullptr;
    g_weather_metrics = nullptr;
    g_weather_updated = nullptr;
    g_weather_mode_pill = nullptr;
    g_weather_mode = nullptr;
    for (int i = 0; i < kWeatherHours; ++i) {
        g_weather_hour_label[i] = nullptr;
        g_weather_hour_icon[i] = nullptr;
        g_weather_hour_temp[i] = nullptr;
    }
    for (int i = 0; i < kWeatherDays; ++i) {
        g_weather_day_label[i] = nullptr;
        g_weather_day_icon[i] = nullptr;
        g_weather_day_bar[i] = nullptr;
        g_weather_day_range[i] = nullptr;
    }
    g_weather_sheet = nullptr;
    g_weather_revision = 0xFFFFFFFFu;

    if (g_music_wave_timer != nullptr) {
        lv_timer_pause(g_music_wave_timer);
    }
    g_music_title = nullptr;
    g_music_artist = nullptr;
    g_music_duration = nullptr;
    g_music_position = nullptr;
    g_music_fill = nullptr;
    g_music_knob = nullptr;
    g_music_play_icon = nullptr;
    g_music_list = nullptr;
    for (int i = 0; i < kMusicWaveBars; ++i) {
        g_music_waves[i] = nullptr;
    }
    g_music_vol_btn_label = nullptr;
    g_music_rows_key.clear();
    g_music_seen_revision = -1;

    g_hanzi_current = nullptr;
    g_hanzi_pinyin = nullptr;
    g_hanzi_meta = nullptr;
    g_hanzi_hint = nullptr;
    g_hanzi_board = nullptr;
    g_hanzi_side_panel = nullptr;
    g_hanzi_dict_card = nullptr;
    g_hanzi_dict_label = nullptr;
    g_hanzi_speed_label = nullptr;
    for (int i = 0; i < 4; ++i) {
        g_hanzi_mode_btns[i] = nullptr;
        g_hanzi_mode_labels[i] = nullptr;
    }
    g_hanzi_btn1_label = nullptr;
    g_hanzi_btn2_label = nullptr;
    g_hanzi_seen_revision = -1;

    g_bright_value = nullptr;
    g_dim_value = nullptr;
    g_off_value = nullptr;
    for (int i = 0; i < 4; ++i) {
        g_gt_value[i] = nullptr;
    }
    g_settings_wifi_sub = nullptr;
    g_settings_about_sub = nullptr;
    g_settings_vol_val = nullptr;
    g_wifi_confirm_modal = nullptr;
    g_theme_modal = nullptr;
    g_home_swipe_active = false;

    if (g_idea_anim_timer != nullptr) {
        lv_timer_pause(g_idea_anim_timer);
    }
    CancelIdeaVoice(false);
    CancelRoutineVoice(false);
    g_idea_render_pending = false;
    g_routine_render_pending = false;
    ResetIdeaStageRefs();
    g_idea_stage_root = nullptr;
    g_idea_filter_modal = nullptr;
    g_idea_done_modal = nullptr;
    g_idea_done_msg = nullptr;
    g_idea_done_list = nullptr;
    for (int i = 0; i < 5; ++i) {
        g_idea_dur_btns[i] = nullptr;
        g_idea_style_btns[i] = nullptr;
    }
    for (int i = 0; i < 3; ++i) {
        g_idea_scene_btns[i] = nullptr;
        g_idea_players_btns[i] = nullptr;
    }
    g_idea_seen_rev = 0xFFFFFFFFu;

    for (int i = 0; i < 3; ++i) {
        g_routine_tab_btns[i] = nullptr;
    }
    g_routine_content = nullptr;
    g_routine_bottom_bar = nullptr;
    g_routine_preset_modal = nullptr;
    g_routine_edit_modal = nullptr;
    g_routine_edit_title = nullptr;
    g_routine_edit_name_lbl = nullptr;
    g_routine_edit_h_lbl = nullptr;
    g_routine_edit_m_lbl = nullptr;
    g_routine_edit_rep_lbl = nullptr;
    g_routine_edit_adv_lbl = nullptr;
    g_routine_edit_int_lbl = nullptr;
    g_routine_quiet_modal = nullptr;
    g_routine_quiet_lbl = nullptr;
    g_routine_school_modal = nullptr;
    g_routine_school_name_lbl = nullptr;
    g_routine_school_h_lbl = nullptr;
    g_routine_school_m_lbl = nullptr;
    g_routine_seen_rev = 0xFFFFFFFFu;
}

void AsyncRebuildForTheme(void*) {
    g_theme_rebuild_pending = false;
    g_theme_external_refresh.store(false, std::memory_order_release);
    g_in_theme_rebuild = true;
    UiManager::GetInstance().RebuildAllPages(ResetAllWidgetPointersForTheme, ui_theme::BgBottom());
    g_in_theme_rebuild = false;
    RefreshStatusBars(QueryDeviceInfo());
}

void TriggerThemeRebuild() {
    if (g_theme_rebuild_pending) {
        return;
    }
    g_theme_rebuild_pending = true;
    lv_async_call(AsyncRebuildForTheme, nullptr);
}

void OnCycleTheme(lv_event_t*) {
    ui_theme::CycleTheme();
    TriggerThemeRebuild();
}

}  // namespace

namespace AppUi {

void SetDisplayFonts(const lv_font_t* large, const lv_font_t* small) {
    g_font_lg = large;
    g_font_sm = small;
}

void SetFontResolver(FontResolver resolver) { g_font_resolver = resolver; }

void SetReconfigureWifiCallback(ReconfigureWifiCallback callback) {
    g_reconfigure_wifi_cb = std::move(callback);
}

void RequestThemeRefresh() {
    g_theme_external_refresh.store(true, std::memory_order_release);
#ifdef ESP_PLATFORM
    if (Display* display = Board::GetInstance().GetDisplay(); display != nullptr) {
        DisplayLockGuard lock(display);
        TriggerThemeRebuild();
    }
#endif
}

void SetScreenSleeping(bool sleeping) {
    g_screen_sleeping.store(sleeping, std::memory_order_release);
    if (!sleeping) {
        g_ui_force_refresh.store(true, std::memory_order_release);
    }
}

bool IsScreenSleeping() { return g_screen_sleeping.load(std::memory_order_acquire); }

void OnGravityOrientationChanged(int quadrant) {
    g_gravity_pending_quadrant.store(quadrant & 3, std::memory_order_release);
    ScheduleGravityEventProcessing();
}

void OnGravityFlatGesture(bool face_up) {
    g_gravity_pending_flat.store(face_up ? 1 : -1, std::memory_order_release);
    ScheduleGravityEventProcessing();
}

void OnGravityUpright(int quadrant) {
    g_gravity_pending_upright.store(quadrant & 3, std::memory_order_release);
    ScheduleGravityEventProcessing();
}

void Initialize(lv_obj_t* root, const lv_font_t* font) {
    static bool s_initialized = false;
    if (s_initialized) {
        ESP_LOGW(kTag, "AppUi::Initialize() called twice, ignored");
        return;
    }
    s_initialized = true;

    ui_theme::Initialize();

    g_font = font;
    if (g_font_lg == nullptr) {
        g_font_lg = font != nullptr ? font : &lv_font_montserrat_14;
    }
    if (g_font_sm == nullptr) {
        g_font_sm = font != nullptr ? font : &lv_font_montserrat_14;
    }

#ifdef ESP_PLATFORM
    InitUiFonts();
#endif

    UiManager& ui = UiManager::GetInstance();
    ui.Initialize(root);
    if (lv_obj_t* layer = ui.OverlayLayer(); layer != nullptr && lv_obj_is_valid(layer)) {
        lv_obj_set_style_bg_color(layer, ui_theme::BgBottom(), 0);
    }

    ui.SetGlobalHideCallback([]() {
        AlarmEditorHide();
        WeatherSheetHide();
        CloseVolumeModal();
        CloseWifiConfirmModal();
        CloseThemeModal();
        CloseIdeaModals();
        CloseRoutineModals();
    });

    ui.RegisterPage(std::make_unique<LifecyclePage>(
        "home", "首页", CreateHomePage,
        []() {
            StartHomeOrbAnim();
            WeatherRender();
            WeatherApp::GetInstance().RequestRefresh(false);
            RefreshHomeLiveState(QueryDeviceInfo());
        },
        []() { StopHomeOrbAnim(); }));
    ui.RegisterPage(
        std::make_unique<LifecyclePage>("launcher", "功能", CreateLauncherPage, []() {}, []() {}));
    ui.RegisterPage(std::make_unique<LifecyclePage>(
        "ai", "AI 对话", CreateAiPage,
        []() {
            AiUpdateStatus(QueryDeviceInfo());
            AiDrainChatQueue();
            if (g_ai_log != nullptr && lv_obj_is_valid(g_ai_log)) {
                lv_obj_scroll_to_y(g_ai_log, LV_COORD_MAX, LV_ANIM_OFF);
            }
        },
        []() {}));
    ui.RegisterPage(std::make_unique<LifecyclePage>(
        "timer", "计时器", CreateTimerPage,
        []() {
            g_timer_seen_rev = 0xFFFFFFFFu;
            TimerRender();
        },
        []() {}));
    ui.RegisterPage(std::make_unique<LifecyclePage>(
        "alarm", "闹钟", CreateAlarmPage, []() { AlarmRender(); }, []() {}));
    ui.RegisterPage(std::make_unique<LifecyclePage>(
        "weather", "天气", CreateWeatherPage,
        []() {
            WeatherRender();
            WeatherApp::GetInstance().RequestRefresh(false);
        },
        []() {}));
    ui.RegisterPage(std::make_unique<LifecyclePage>(
        "music", "在线音乐", CreateMusicPage,
        []() {
            MusicRender();
            UpdateMusicWaveTimerState();
        },
        []() {
            if (g_music_wave_timer != nullptr) {
                lv_timer_pause(g_music_wave_timer);
            }
        }));
    ui.RegisterPage(std::make_unique<LifecyclePage>(
        "hanzi", "学写字", CreateHanziPage,
        []() {
            hanzi::Lesson::Get().EnsureCurrentFetched();
            HanziSync();
            UpdateHanziTimerState();
        },
        []() {
            if (g_hanzi_timer != nullptr) {
                lv_timer_pause(g_hanzi_timer);
            }
            g_hanzi_touch_active = false;
        }));
    ui.RegisterPage(std::make_unique<LifecyclePage>(
        "settings", "设置", CreateSettingsPage, []() { RefreshSettingsLive(); }, []() {}));
    ui.RegisterPage(std::make_unique<LifecyclePage>(
        "ideabox", "灵感盲盒", CreateIdeaBoxPage,
        []() {
            IdeaBoxRender();
            UpdateIdeaAnimTimerState();
            if (!g_in_theme_rebuild &&
                ideabox::IdeaBoxApp::GetInstance().CurrentStage() == ideabox::Stage::kRecommend) {
                /* 点开灵感盲盒时主动让小智自然介绍当前抽到的活动（若已在语音对话中则不重复打断） */
                ScheduleIdeaVoice("介绍灵感盲盒", 350, true);
            }
        },
        []() {
            if (g_idea_anim_timer != nullptr) {
                lv_timer_pause(g_idea_anim_timer);
            }
            if (!g_in_theme_rebuild) {
                /* 返回退出灵感盲盒时立即断开语音交互，并复位阶段到推荐首页 */
                CancelIdeaVoice(true);
                ideabox::IdeaBoxApp::GetInstance().ExitChallenge();
            }
        }));
    ui.RegisterPage(std::make_unique<LifecyclePage>(
        "routine", "日常提醒", CreateRoutinePage,
        []() {
            RoutineRender();
            if (!g_in_theme_rebuild) {
                ScheduleRoutineVoice(g_routine_tab == 1
                                         ? "查看上学准备"
                                         : (g_routine_tab == 2 ? "查看喝水提醒" : "查看日常提醒"),
                                     350, true);
            }
        },
        []() {
            if (!g_in_theme_rebuild) {
                CancelRoutineVoice(true);
            }
        }));

    AlarmApp::GetInstance().Initialize();
    WeatherApp::GetInstance().Initialize();
    hanzi::Lesson::Get().Initialize();
    ideabox::IdeaBoxApp::GetInstance().Initialize();
    routine::RoutineApp::GetInstance().Initialize();
#ifdef ESP_PLATFORM
    WeatherApp::GetInstance().SetNetworkReadyChecker([]() {
        switch (Application::GetInstance().GetDeviceState()) {
            case kDeviceStateIdle:
            case kDeviceStateConnecting:
            case kDeviceStateListening:
            case kDeviceStateSpeaking:
            case kDeviceStateNotifying:
                return WifiManager::GetInstance().IsConnected();
            default:
                return false;
        }
    });
#endif
    InstallAlarmHandler();
    InstallTimerHandler();
    InstallRoutineHandler();

#ifdef ESP_PLATFORM
    Application::GetInstance().RegisterChatTextCallback(
        [](const char* role, const std::string& text) { AiEnqueueChat(role, text); });
#else
    XzClient::Get().RegisterChatTextCallback(
        [](const char* role, const std::string& text) { AiEnqueueChat(role, text); });
#endif
    AiEnqueueChat("assistant", "你好，我是小智。有什么可以帮你？");

    static lv_timer_t* s_app_tick = nullptr;
    if (s_app_tick == nullptr) {
        s_app_tick = lv_timer_create(AppTick, 500, nullptr);
    }

    ui.ShowPage("home", true);

    ESP_LOGI(kTag, "App UI ready (480x480 rounded AMOLED optimized)");
}

}  // namespace AppUi
