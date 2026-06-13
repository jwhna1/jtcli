#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <utility>

#include "hui/foundation/color.hpp"
#include "hui/object/widget.hpp"
#include "hui/property/property.hpp"
#include "hui/render/paint_context.hpp"

// jtUI TextInput
// 维护：jtai 团队（曾能混 <jwhna1@gmail.com>）

namespace hui {

enum class TextInputState {
    Default,
    Error,
    Success,
};

class TextInput : public Widget {
  public:
    TextInput() = default;

    explicit TextInput(std::string placeholder) : placeholder_(std::move(placeholder)) {}

    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "TextInput";
    }

    [[nodiscard]] const std::string& placeholder() const noexcept {
        return placeholder_;
    }

    void set_placeholder(std::string placeholder);

    [[nodiscard]] const std::string& text() const noexcept {
        return text_.get();
    }

    void set_text(std::string text);

    void append_char(char value);

    void backspace();

    [[nodiscard]] Property<std::string>& text_property() noexcept {
        return text_;
    }

    // 字段外的显示：label（字段上方）、helper_text（字段下方）。
    // helper_text 在 error 态自动变红；Default 态走 theme.text_muted。
    void set_label(std::string label);
    void set_helper_text(std::string helper);

    // 前缀/后缀：一般是图标字符（🔍 / ✕ / 眼睛 / 日历），也可以是短文本（"@"、"/kg"）。
    void set_leading(std::string content);
    void set_trailing(std::string content);

    void set_state(TextInputState state) noexcept;

    // 密码态：字符显示为 '•'。
    void set_password(bool password) noexcept;
    [[nodiscard]] bool password() const noexcept { return password_; }

    // 选区内的子串。无选区时返回空串。Ctrl+C / 右键复制 用这条路径。
    [[nodiscard]] std::string selected_text() const;

    // ---------- 静态注入点 (jtUI 不直接依赖宿主的剪贴板 / 菜单) -----------
    //
    // jtUI 自身不引 Win32 / Wayland 等平台 API。剪贴板与右键菜单是宿主层
    // (jtcli) 的职责。控件层只在事件命中时回调宿主注入的函数,语义解耦。
    //
    // - clipboard_writer: Ctrl+C 命中 + 非密码 + 有选区 时把选区文本送出去
    //   (宿主写入系统剪贴板)。未注入则 Ctrl+C 无效果(仍消费事件,防止落到
    //   下层 widget)。
    // - right_click_handler: 鼠标右键(MouseDown / Right)落在控件上时调,
    //   宿主可在此弹出自己的 ContextMenu(复制 / 粘贴 / etc.)。未注入则
    //   什么都不做。回调收到 TextInput 自身的引用,方便回查 selected_text()
    //   / password() / 调 insert_bytes_at_cursor() 等。
    using ClipboardWriter   = std::function<void(const std::string&)>;
    using RightClickHandler = std::function<void(TextInput&, PointF)>;
    static void set_clipboard_writer(ClipboardWriter writer);
    static void set_right_click_handler(RightClickHandler handler);

    [[nodiscard]] bool accepts_focus() const noexcept override {
        return enabled();
    }

    // 光标和选区。selection_anchor_ == cursor_pos_ 时无选区；不等时为选区两端
    // （min/max 由两者排序得出）。所有索引以 std::string byte index 计算（v1 仅 ASCII）。
    [[nodiscard]] std::size_t cursor_pos() const noexcept {
        return cursor_pos_;
    }
    [[nodiscard]] std::size_t selection_anchor() const noexcept {
        return selection_anchor_;
    }
    [[nodiscard]] bool has_selection() const noexcept {
        return selection_anchor_ != cursor_pos_;
    }
    [[nodiscard]] std::size_t selection_min() const noexcept {
        return selection_anchor_ < cursor_pos_ ? selection_anchor_ : cursor_pos_;
    }
    [[nodiscard]] std::size_t selection_max() const noexcept {
        return selection_anchor_ > cursor_pos_ ? selection_anchor_ : cursor_pos_;
    }

    // 直接挪光标。extend_selection = true（典型场景：Shift+方向键）保留 anchor，
    // 仅移 cursor_pos_，从而扩展或收缩选区。false（普通方向键）让 anchor 跟着走，
    // 选区被清空。
    void set_cursor_pos(std::size_t pos, bool extend_selection = false) noexcept;

    bool on_text_input(char value) override;

    bool on_key_down(std::int32_t key_code) override;

    bool on_event(Event& ev) override;

    // 拖动选区 — jtUI dispatcher 在按住鼠标后的 MouseMove 走 on_mouse_move
    // 虚函数,不再走 on_event(参考 §pointer-move-routing)。所以拖选必须
    // 在这条路径上写;未按住的 hover-move 也走这,用 dragging_ 区分。
    void on_mouse_move(PointF position) override;

    void paint(PaintContext& context) const override;

  private:
    // 字节索引换算:click 的 x 坐标 → 文本字节位置。复用 paint() 中
    // kCharAdvance 估算(v1 ASCII 简化,与选区高亮同套算法)。
    [[nodiscard]] std::size_t byte_index_at_x(float x) const noexcept;

    // 在 cursor 处插入字符（若有选区则先删选区）。on_text_input / on_event 里的 TextInput
    // 共用这条路径,确保选区语义一致。
    void insert_char_at_cursor(char value);
    // 在 cursor 处插入 UTF-8 字节串(若有选区则先删选区)。CJK / IME 提交走这条
    // 路径,因为单 char 容不下完整码点;字节序列 cursor_pos_ 按字节推进。
    void insert_bytes_at_cursor(const std::string& utf8);
    // 删除当前选区（必须 has_selection）。
    void delete_selection();
    // 内部 setter：替换 text 同时把 cursor / anchor 都设到 new_cursor。
    void replace_text(std::string new_text, std::size_t new_cursor);
    // 处理 KeyDown 的核心，旧 on_key_down(key) 走 shift=false 的分支。
    bool handle_key_down(std::int32_t key_code, bool shift);

    std::string placeholder_{"Type here"};
    std::string label_{};
    std::string helper_{};
    std::string leading_{};
    std::string trailing_{};
    Property<std::string> text_{};
    std::size_t cursor_pos_{0};
    std::size_t selection_anchor_{0};
    TextInputState state_{TextInputState::Default};
    bool password_{false};
    // 鼠标 Left 按下到松开期间为 true,on_mouse_move 据此区分"hover 移动
    // (no-op)"和"拖选(扩选区)"。MouseUp/MouseLeave 时复位。
    bool dragging_{false};
};

} // namespace hui
