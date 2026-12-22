#include "cli_i18n.hpp"
// ANSI terminal wizards with RAII terminal-state restoration.
#include "cli_scaffold.hpp"
#include "cli_project.hpp"
#include "cli_files.hpp"
#include <yaml-cpp/yaml.h>
#include "r2r/core/primitive_catalog.hpp"
#include "r2r/core/native_primitive.hpp"
#include <set>

#include <termios.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <algorithm>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <iomanip>
#include <string>
#include <vector>

#include <openssl/rand.h>   // Wizard for "random generation of cluster_secret"

namespace r2r::scaffold {
namespace {

// ---------------------------------------------------------------------------
// UTF-8 display column width
// ---------------------------------------------------------------------------
// Counts 2 columns of the UTF-8 serial decoded points, East Asia wide characters (CJK/ full angle/ common symbol range), and the remaining 1 column.
// Overwrite is not intended to be complete, only the number of symbols commonly used in Chinese / is requested, so that the menu column is aligned.
size_t display_width(const std::string& s) {
    size_t w = 0;
    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = s[i];
        uint32_t cp = 0;
        int len = 1;
        if (c < 0x80) { cp = c; len = 1; }
        else if ((c >> 5) == 0x6) { cp = c & 0x1F; len = 2; }
        else if ((c >> 4) == 0xE) { cp = c & 0x0F; len = 3; }
        else if ((c >> 3) == 0x1E) { cp = c & 0x07; len = 4; }
        else { cp = c; len = 1; }
        for (int k = 1; k < len && i + k < s.size(); ++k)
            cp = (cp << 6) | (s[i + k] & 0x3F);
        i += len;
        bool wide =
            (cp >= 0x1100 && cp <= 0x115F) ||   // Hangul Jamo
            (cp >= 0x2E80 && cp <= 0x303E) ||   // CJK Chief / Pointpoint
            (cp >= 0x3041 && cp <= 0x33FF) ||   // Hypothetical/CJK symbol
            (cp >= 0x3400 && cp <= 0x4DBF) ||   // CJK Extension A
            (cp >= 0x4E00 && cp <= 0x9FFF) ||   // CJK Unified expression
            (cp >= 0xA000 && cp <= 0xA4CF) ||   // Yiwen!
            (cp >= 0xAC00 && cp <= 0xD7A3) ||   // Synthetic sound
            (cp >= 0xF900 && cp <= 0xFAFF) ||   // CJK Compatibility Expression
            (cp >= 0xFE30 && cp <= 0xFE4F) ||   // CJK Compatible Forms
            (cp >= 0xFF00 && cp <= 0xFF60) ||   // ASCII full-angle
            (cp >= 0xFFE0 && cp <= 0xFFE6) ||
            (cp >= 0x20000 && cp <= 0x3FFFD);   // CJK Extension B+
        w += wide ? 2 : 1;
    }
    return w;
}

// Right fills spaces to the width of the target display.
std::string pad_to(const std::string& s, size_t target) {
    size_t w = display_width(s);
    if (w >= target) return s;
    return s + std::string(target - w, ' ');
}

// ---------------------------------------------------------------------------
// RAII + signal recovery
// ---------------------------------------------------------------------------
struct termios g_orig_termios;
bool g_raw_active = false;

void restore_terminal() {
    if (g_raw_active) {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_orig_termios);
        std::fputs("\033[?25h\033[0m", stdout);  // Show cursor, duplicate properties
        std::fflush(stdout);
        g_raw_active = false;
    }
}

void on_signal(int sig) {
    restore_terminal();
    std::signal(sig, SIG_DFL);
    std::raise(sig);
}

struct RawMode {
    bool ok = false;
    bool owner = false;
    RawMode() {
        if (g_raw_active) { ok = true; return; }
        if (tcgetattr(STDIN_FILENO, &g_orig_termios) != 0) return;
        struct termios raw = g_orig_termios;
        raw.c_lflag &= ~(ICANON | ECHO);
        raw.c_iflag &= ~(IXON | ICRNL);
        raw.c_cc[VMIN] = 1;
        raw.c_cc[VTIME] = 0;
        if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) != 0) return;
        g_raw_active = true;
        owner = true;
        ok = true;
        std::signal(SIGINT, on_signal);
        std::signal(SIGTERM, on_signal);
        std::fputs("\033[?25l", stdout);  // Hide Cursor
        std::fflush(stdout);
    }
    ~RawMode() {
        if (!owner) return;
        restore_terminal();
        std::signal(SIGINT, SIG_DFL);
        std::signal(SIGTERM, SIG_DFL);
    }
};

// ---------------------------------------------------------------------------
// Input: Read a "key"
// ---------------------------------------------------------------------------
enum Key {
    KEY_UP = -1, KEY_DOWN = -2, KEY_LEFT = -3, KEY_RIGHT = -4,
    KEY_ENTER = -5, KEY_ESC = -6, KEY_BACKSPACE = -7,
    KEY_HOME = -8, KEY_END = -9, KEY_DELETE = -10, KEY_EOF = -11
};

int read_key() {
    unsigned char c;
    ssize_t n = read(STDIN_FILENO, &c, 1);
    if (n <= 0) return KEY_EOF;
    if (c == '\r' || c == '\n') return KEY_ENTER;
    if (c == 127 || c == 8) return KEY_BACKSPACE;
    if (c == 27) {
        unsigned char seq[2];
        if (read(STDIN_FILENO, &seq[0], 1) <= 0) return KEY_ESC;
        if (seq[0] != '[' && seq[0] != 'O') return KEY_ESC;
        if (read(STDIN_FILENO, &seq[1], 1) <= 0) return KEY_ESC;
        switch (seq[1]) {
            case 'A': return KEY_UP;
            case 'B': return KEY_DOWN;
            case 'C': return KEY_RIGHT;
            case 'D': return KEY_LEFT;
            case 'H': return KEY_HOME;
            case 'F': return KEY_END;
            case '3': { unsigned char t; if (read(STDIN_FILENO, &t, 1) > 0 && t == '~') return KEY_DELETE; return KEY_ESC; }
            case '1': case '7': { unsigned char t; read(STDIN_FILENO, &t, 1); return KEY_HOME; }
            case '4': case '8': { unsigned char t; read(STDIN_FILENO, &t, 1); return KEY_END; }
        }
        return KEY_ESC;
    }
    return c;
}

// ---------------------------------------------------------------------------
// Draw primitive and colour
// ---------------------------------------------------------------------------
const char* INV = "\033[7m";
const char* RST = "\033[0m";
const char* DIM = "\033[2m";
const char* RED = "\033[1;31m";
const char* GRN = "\033[1;32m";
const char* CYN = "\033[1;36m";
const char* BLU = "\033[1;34m";

void clear_screen() { std::fputs("\033[2J\033[H", stdout); }

// Uniform title bar.
void header(const std::string& title) {
    clear_screen();
    std::printf("\r\n  %s%s%s\r\n", CYN, title.c_str(), RST);
    std::printf("  %s%s%s\r\n\r\n", DIM,
                "──────────────────────────────────────────────", RST);
}

// Bottom pointer.
void footer(const std::string& hint) {
    std::printf("\r\n  %s%s%s\r\n", DIM, hint.c_str(), RST);
    std::fflush(stdout);
}

// A row of "label + values" with labels aligned to 14 columns by displaying column widths. The whole row is inverted when selected is displayed.
void draw_row(bool selected, const std::string& label, const std::string& value) {
    std::string line = "  " + pad_to(label, 14) + "  " + value;
    if (selected) std::printf("%s%s%s\r\n", INV, line.c_str(), RST);
    else std::printf("%s\r\n", line.c_str());
}

// Keep the selected field visible while reserving space for status and controls.
template <typename Rows, typename Label, typename Value>
void draw_fields(const Rows& rows, int selected, Label label, Value value) {
    struct winsize size {};
    const int height = ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_row > 0
        ? size.ws_row : 24;
    const int count = static_cast<int>(rows.size());
    const int visible = std::min(count, std::max(1, height - 10));
    const int first = std::clamp(selected - visible / 2, 0, count - visible);
    for (int i = first; i < first + visible; ++i)
        draw_row(selected == i, label(rows[i]), value(rows[i]));
    if (visible < count)
        std::printf(r2r::cli::tr("  %s字段 %d–%d / %d · ↑↓ 滚动%s\r\n"), DIM, first + 1, first + visible, count, RST);
}

// ---------------------------------------------------------------------------
// A single line text edit box (mode). Returns true= confirmation, false=Esc cancels.
// ---------------------------------------------------------------------------
bool edit_line(const std::string& prompt, std::string& buf, const std::string& tip = "") {
    std::string s = buf;
    size_t cur = s.size();  // Byte Cursor (editor ASCII/ blending is sufficient)
    for (;;) {
        header(r2r::cli::tr("编辑"));
        std::printf("  %s\r\n", prompt.c_str());
        if (!tip.empty()) std::printf("  %s%s%s\r\n", DIM, tip.c_str(), RST);
        std::printf("\r\n  > ");
        std::fputs("\033[?25h", stdout);  // Show cursor
        std::fputs(s.c_str(), stdout);
        footer(r2r::cli::tr("Enter 确认   Esc 取消"));
        std::fflush(stdout);

        int k = read_key();
        if (k == KEY_ENTER) { std::fputs("\033[?25l", stdout); buf = s; return true; }
        if (k == KEY_ESC || k == KEY_EOF) { std::fputs("\033[?25l", stdout); return false; }
        if (k == KEY_BACKSPACE) {
            // Backup: delete a full UTF-8 character
            if (cur > 0) {
                size_t p = cur - 1;
                while (p > 0 && (static_cast<unsigned char>(s[p]) & 0xC0) == 0x80) p--;
                s.erase(p, cur - p);
                cur = p;
            }
            continue;
        }
        if (k == KEY_HOME) { cur = 0; continue; }
        if (k == KEY_END) { cur = s.size(); continue; }
        if (k >= 32 && k < 127) { s.insert(s.begin() + cur, static_cast<char>(k)); cur++; }
        else if (k >= 128) {
            // Multibytes UTF-8: First bytes read, remaining bytes read by length, fully inserted
            unsigned char c0 = static_cast<unsigned char>(k);
            int len = ((c0 >> 5) == 0x6) ? 2 : ((c0 >> 4) == 0xE) ? 3 : ((c0 >> 3) == 0x1E) ? 4 : 1;
            std::string ch(1, static_cast<char>(c0));
            for (int j = 1; j < len; ++j) {
                unsigned char b;
                if (read(STDIN_FILENO, &b, 1) <= 0) break;
                ch.push_back(static_cast<char>(b));
            }
            s.insert(cur, ch);
            cur += ch.size();
        }
    }
}

bool edit_double(const std::string& prompt, double& val) {
    std::string buf = std::to_string(val);
    // Get rid of the extra Zero.
    if (buf.find('.') != std::string::npos) {
        while (buf.back() == '0') buf.pop_back();
        if (buf.back() == '.') buf.push_back('0');
    }
    if (!edit_line(prompt, buf, "0.0 ~ 1.0")) return false;
    try { val = std::stod(buf); } catch (...) {}
    return true;
}

// → Cycle Selector (mode). Returns selected index; Esc returns -1.
int choose_cycle(const std::string& prompt, const std::vector<std::string>& opts, int cur) {
    for (;;) {
        header(prompt);
        std::fputs("  ", stdout);
        for (int i = 0; i < (int)opts.size(); ++i) {
            if (i == cur) std::printf("%s  %s  %s ", INV, opts[i].c_str(), RST);
            else std::printf("  %s   ", opts[i].c_str());
        }
        std::fputs("\r\n", stdout);
        footer(r2r::cli::tr("← → 切换   Enter 确认   Esc 取消"));
        int k = read_key();
        if (k == KEY_ENTER) return cur;
        if (k == KEY_ESC || k == KEY_EOF) return -1;
        if (k == KEY_LEFT) cur = (cur - 1 + (int)opts.size()) % (int)opts.size();
        if (k == KEY_RIGHT) cur = (cur + 1) % (int)opts.size();
    }
}

// Boolean switch.
bool toggle_bool(const std::string& prompt, bool cur) {
    std::vector<std::string> opts = {r2r::cli::tr("否"), r2r::cli::tr("是")};
    int r = choose_cycle(prompt, opts, cur ? 1 : 0);
    return r < 0 ? cur : (r == 1);
}

// ---------------------------------------------------------------------------
// Edit individual parameters (full field: / type / default / indicates that / must fill in the / list)
// ---------------------------------------------------------------------------
void edit_one_arg(ArgDraft& a) {
    int sel = 0;
    for (;;) {
        header(r2r::cli::tr("编辑参数"));
        std::string enum_disp = a.enum_values.empty() ? r2r::cli::tr("(无)") : "";
        for (size_t i = 0; i < a.enum_values.size(); ++i)
            enum_disp += a.enum_values[i] + (i + 1 < a.enum_values.size() ? ", " : "");
        draw_row(sel == 0, r2r::cli::tr("名称"), a.name.empty() ? r2r::cli::tr("(必填)") : a.name);
        draw_row(sel == 1, r2r::cli::tr("类型"), a.type);
        draw_row(sel == 2, r2r::cli::tr("默认值"), a.default_literal.empty() ? r2r::cli::tr("(空)") : a.default_literal);
        draw_row(sel == 3, r2r::cli::tr("说明"), a.summary.empty() ? r2r::cli::tr("(无)") : a.summary);
        draw_row(sel == 4, r2r::cli::tr("必填"), a.required ? r2r::cli::tr("是") : r2r::cli::tr("否"));
        draw_row(sel == 5, r2r::cli::tr("枚举取值"), enum_disp);
        footer(r2r::cli::tr("↑↓ 选择   Enter 编辑   Esc/q 完成"));
        int k = read_key();
        if (k == KEY_ESC || k == 'q' || k == KEY_EOF) return;
        if (k == KEY_UP) { if (sel > 0) sel--; }
        else if (k == KEY_DOWN) { if (sel < 5) sel++; }
        else if (k == KEY_ENTER) {
            switch (sel) {
                case 0: edit_line(r2r::cli::tr("参数名（合法标识符）"), a.name); break;
                case 1: {
                    int idx = 0;
                    for (int i = 0; i < (int)kArgTypes.size(); ++i) if (kArgTypes[i] == a.type) idx = i;
                    int r = choose_cycle(r2r::cli::tr("参数类型"), kArgTypes, idx);
                    if (r >= 0) a.type = kArgTypes[r];
                    break;
                }
                case 2: edit_line(r2r::cli::tr("默认值（按类型填，字符串不用加引号）"), a.default_literal); break;
                case 3: edit_line(r2r::cli::tr("参数说明（一行）"), a.summary); break;
                case 4: a.required = toggle_bool(r2r::cli::tr("是否必填"), a.required); break;
                case 5: {
                    std::string csv;
                    for (size_t i = 0; i < a.enum_values.size(); ++i)
                        csv += a.enum_values[i] + (i + 1 < a.enum_values.size() ? "," : "");
                    if (edit_line(r2r::cli::tr("枚举取值（逗号分隔，留空=无枚举）"), csv, r2r::cli::tr("例：fast,accurate"))) {
                        a.enum_values.clear();
                        size_t start = 0;
                        while (start <= csv.size()) {
                            auto comma = csv.find(',', start);
                            std::string v = csv.substr(start, comma == std::string::npos
                                                                 ? std::string::npos : comma - start);
                            // Go to the bottom space.
                            size_t b = v.find_first_not_of(' '), e = v.find_last_not_of(' ');
                            if (b != std::string::npos) a.enum_values.push_back(v.substr(b, e - b + 1));
                            if (comma == std::string::npos) break;
                            start = comma + 1;
                        }
                    }
                    break;
                }
            }
        }
    }
}

void edit_args(std::vector<ArgDraft>& args) {
    int sel = 0;
    for (;;) {
        header(r2r::cli::tr("参数列表"));
        int n = (int)args.size();
        for (int i = 0; i < n; ++i) {
            std::string v = args[i].type;
            if (!args[i].default_literal.empty()) v += " = " + args[i].default_literal;
            if (args[i].required) v += r2r::cli::tr("  [必填]");
            if (!args[i].enum_values.empty()) v += r2r::cli::tr("  {枚举}");
            draw_row(sel == i, args[i].name.empty() ? r2r::cli::tr("(未命名)") : args[i].name, v);
        }
        draw_row(sel == n, r2r::cli::tr("＋ 新增参数"), "");
        footer(r2r::cli::tr("↑↓ 移动   Enter 编辑/新增   d 删除   Esc/q 返回"));
        int k = read_key();
        if (k == KEY_ESC || k == 'q' || k == KEY_EOF) return;
        if (k == KEY_UP) { if (sel > 0) sel--; }
        else if (k == KEY_DOWN) { if (sel < n) sel++; }
        else if (k == 'd') { if (sel < n) { args.erase(args.begin() + sel); if (sel > 0) sel--; } }
        else if (k == KEY_ENTER) {
            if (sel == n) { ArgDraft a; edit_one_arg(a); if (!a.name.empty()) args.push_back(a); }
            else edit_one_arg(args[sel]);
        }
    }
}

// ---------------------------------------------------------------------------
// Edit a single port (to be filled in by / data format / description /)
// ---------------------------------------------------------------------------
void edit_one_port(PortDraft& p, bool is_input) {
    int sel = 0;
    int max_sel = is_input ? 4 : 3;  // Output port no required
    for (;;) {
        header(is_input ? r2r::cli::tr("编辑输入端口") : r2r::cli::tr("编辑输出端口"));
        draw_row(sel == 0, r2r::cli::tr("名称"), p.name.empty() ? r2r::cli::tr("(必填)") : p.name);
        draw_row(sel == 1, r2r::cli::tr("消息类型"), p.data_type.empty() ? "r2r_msgs/msg/Bytes" : p.data_type);
        draw_row(sel == 2, r2r::cli::tr("传输方式"), p.method == "rpc" ? r2r::cli::tr("rpc（blob 按端口路由）") : r2r::cli::tr("stream（流隧道）"));
        draw_row(sel == 3, r2r::cli::tr("说明"), p.summary.empty() ? r2r::cli::tr("(无)") : p.summary);
        if (is_input) draw_row(sel == 4, r2r::cli::tr("必需"), p.required ? r2r::cli::tr("是") : r2r::cli::tr("否"));
        footer(r2r::cli::tr("↑↓ 选择   Enter 编辑   Esc/q 完成"));
        int k = read_key();
        if (k == KEY_ESC || k == 'q' || k == KEY_EOF) return;
        if (k == KEY_UP) { if (sel > 0) sel--; }
        else if (k == KEY_DOWN) { if (sel < max_sel) sel++; }
        else if (k == KEY_ENTER) {
            switch (sel) {
                case 0: edit_line(r2r::cli::tr("端口名（合法标识符）"), p.name); break;
                case 1: edit_line(r2r::cli::tr("消息类型（如 sensor_msgs/msg/Image；留空 = r2r_msgs/msg/Bytes）"), p.data_type); break;
                case 2: {
                    std::vector<std::string> opts = {r2r::cli::tr("stream（流隧道）"), r2r::cli::tr("rpc（blob 按端口路由）")};
                    int r = choose_cycle(r2r::cli::tr("传输方式"), opts, p.method == "rpc" ? 1 : 0);
                    if (r >= 0) p.method = (r == 1) ? "rpc" : "stream";
                    break;
                }
                case 3: edit_line(r2r::cli::tr("端口说明（一行）"), p.summary); break;
                case 4: if (is_input) p.required = toggle_bool(r2r::cli::tr("是否必需"), p.required); break;
            }
        }
    }
}

void edit_ports(std::vector<PortDraft>& ports, bool is_input) {
    int sel = 0;
    const char* title = is_input ? r2r::cli::tr("输入端口") : r2r::cli::tr("输出端口");
    for (;;) {
        header(title);
        int n = (int)ports.size();
        for (int i = 0; i < n; ++i) {
            std::string v = ports[i].data_type.empty() ? "" : ("[" + ports[i].data_type + "]");
            if (ports[i].method == "rpc") v += "  (rpc)";
            if (is_input && !ports[i].required) v += r2r::cli::tr("  (可选)");
            draw_row(sel == i, ports[i].name.empty() ? r2r::cli::tr("(未命名)") : ports[i].name, v);
        }
        draw_row(sel == n, std::string(r2r::cli::tr("＋ 新增")) + title, "");
        footer(r2r::cli::tr("↑↓ 移动   Enter 编辑/新增   d 删除   Esc/q 返回"));
        int k = read_key();
        if (k == KEY_ESC || k == 'q' || k == KEY_EOF) return;
        if (k == KEY_UP) { if (sel > 0) sel--; }
        else if (k == KEY_DOWN) { if (sel < n) sel++; }
        else if (k == 'd') { if (sel < n) { ports.erase(ports.begin() + sel); if (sel > 0) sel--; } }
        else if (k == KEY_ENTER) {
            if (sel == n) { PortDraft p; edit_one_port(p, is_input); if (!p.name.empty()) ports.push_back(p); }
            else edit_one_port(ports[sel], is_input);
        }
    }
}

// ---------------------------------------------------------------------------
// Edit a list of signals (name / description)
// ---------------------------------------------------------------------------
void edit_one_signal(SignalDraft& s) {
    int sel = 0;
    for (;;) {
        header(r2r::cli::tr("编辑信号"));
        draw_row(sel == 0, r2r::cli::tr("名称"), s.name.empty() ? r2r::cli::tr("(必填)") : s.name);
        draw_row(sel == 1, r2r::cli::tr("说明"), s.summary.empty() ? r2r::cli::tr("(无)") : s.summary);
        footer(r2r::cli::tr("↑↓ 选择   Enter 编辑   Esc/q 完成"));
        int k = read_key();
        if (k == KEY_ESC || k == 'q' || k == KEY_EOF) return;
        if (k == KEY_UP) { if (sel > 0) sel--; }
        else if (k == KEY_DOWN) { if (sel < 1) sel++; }
        else if (k == KEY_ENTER) {
            if (sel == 0) edit_line(r2r::cli::tr("信号名（合法标识符）"), s.name);
            else edit_line(r2r::cli::tr("信号说明（一行）"), s.summary);
        }
    }
}

void edit_signals(std::vector<SignalDraft>& sigs, const std::string& title) {
    int sel = 0;
    for (;;) {
        header(title);
        int n = (int)sigs.size();
        for (int i = 0; i < n; ++i)
            draw_row(sel == i, sigs[i].name.empty() ? r2r::cli::tr("(未命名)") : sigs[i].name,
                     sigs[i].summary);
        draw_row(sel == n, r2r::cli::tr("＋ 新增信号"), "");
        footer(r2r::cli::tr("↑↓ 移动   Enter 编辑/新增   d 删除   Esc/q 返回"));
        int k = read_key();
        if (k == KEY_ESC || k == 'q' || k == KEY_EOF) return;
        if (k == KEY_UP) { if (sel > 0) sel--; }
        else if (k == KEY_DOWN) { if (sel < n) sel++; }
        else if (k == 'd') { if (sel < n) { sigs.erase(sigs.begin() + sel); if (sel > 0) sel--; } }
        else if (k == KEY_ENTER) {
            if (sel == n) { SignalDraft s; edit_one_signal(s); if (!s.name.empty()) sigs.push_back(s); }
            else edit_one_signal(sigs[sel]);
        }
    }
}

// ---------------------------------------------------------------------------
// Edit node_requirements (KEY = VALUE map)
// ---------------------------------------------------------------------------
void edit_node_reqs(std::map<std::string, std::string>& reqs) {
    int sel = 0;
    for (;;) {
        header(r2r::cli::tr("节点要求 node_requirements"));
        std::vector<std::pair<std::string, std::string>> items(reqs.begin(), reqs.end());
        int n = (int)items.size();
        for (int i = 0; i < n; ++i)
            draw_row(sel == i, items[i].first, items[i].second);
        draw_row(sel == n, r2r::cli::tr("＋ 新增要求"), "");
        footer(r2r::cli::tr("↑↓ 移动   Enter 编辑/新增   d 删除   Esc/q 返回"));
        int k = read_key();
        if (k == KEY_ESC || k == 'q' || k == KEY_EOF) return;
        if (k == KEY_UP) { if (sel > 0) sel--; }
        else if (k == KEY_DOWN) { if (sel < n) sel++; }
        else if (k == 'd') { if (sel < n) { reqs.erase(items[sel].first); if (sel > 0) sel--; } }
        else if (k == KEY_ENTER) {
            std::string key = (sel < n) ? items[sel].first : "";
            std::string val = (sel < n) ? items[sel].second : "";
            std::string newkey = key;
            if (edit_line(r2r::cli::tr("要求键（如 type）"), newkey) && !newkey.empty()) {
                if (edit_line(r2r::cli::tr("要求值（如 VisionSensor）"), val)) {
                    if (sel < n && newkey != key) reqs.erase(key);
                    reqs[newkey] = val;
                }
            }
        }
    }
}

}  // namespace

namespace {
void edit_contract_json(const std::string& title,nlohmann::json& value) {
    auto text=value.is_null()?std::string():value.dump();
    if(!edit_line(title+r2r::cli::tr("（JSON 或 @文件路径，留空清除）"),text))return;
    try {
        if(text.empty())value=nullptr;
        else value=scaffold_json(text);
    } catch(const std::exception& error) {
        std::printf(r2r::cli::tr("\r\n%s\r\n按任意键返回"),error.what());read_key();
    }
}
}

// ---------------------------------------------------------------------------
// Main Wizard
// ---------------------------------------------------------------------------
bool run_primitive_wizard(PrimitiveDraft& d) {
    RawMode raw;
    if (!raw.ok) {
        std::cerr << r2r::cli::tr("无法进入终端原始模式，请改用 flag 形式。\n");
        return false;
    }
    int sel = 0;
    for (;;) {
        header(r2r::cli::tr("R2R 新建原语"));

        // action: 0id 1cost 2summary 3args 4inputs 5outputs 6signals 7node_req 8resident
        struct Row { std::string label, value; int action; };
        std::vector<Row> rows;
        auto identity = d;
        const auto identity_error = prepare_primitive_identity(identity);
        rows.push_back({r2r::cli::tr("原语 ID"), d.id.empty() ? r2r::cli::tr("(必填)") :
            identity_error.empty() ? identity.id : d.id, 0});
        { std::string cs = std::to_string(d.cost);
          if (cs.find('.') != std::string::npos) { while (cs.back()=='0') cs.pop_back(); if (cs.back()=='.') cs.push_back('0'); }
          rows.push_back({"Cost", cs, 1}); }
        rows.push_back({r2r::cli::tr("摘要"), d.summary.empty() ? r2r::cli::tr("(建议填写)") : d.summary, 2});
        rows.push_back({r2r::cli::tr("参数"), "(" + std::to_string(d.args.size()) + ") ›", 3});
        rows.push_back({r2r::cli::tr("输入端口"), "(" + std::to_string(d.inputs.size()) + ") ›", 4});
        rows.push_back({r2r::cli::tr("输出端口"), "(" + std::to_string(d.outputs.size()) + ") ›", 5});
        rows.push_back({r2r::cli::tr("信号"), "emit " + std::to_string(d.emits.size()) +
                                " / wait " + std::to_string(d.waits.size()) + " ›", 6});
        rows.push_back({r2r::cli::tr("节点要求"), "(" + std::to_string(d.node_requirements.size()) + ") ›", 7});
        rows.push_back({r2r::cli::tr("执行模式"), (!d.operation_protocol.empty() ? r2r::cli::tr("常驻操作 (") + d.operation_protocol + ")" :
            d.resident ? r2r::cli::tr("持续采集/发布") : d.kind=="replica-stage" ? "replica-stage" :
            d.kind=="model-arbiter"?r2r::cli::tr("模型仲裁器"):d.kind=="arbiter"?r2r::cli::tr("自定义仲裁器"):d.task_service?r2r::cli::tr("共享请求服务"):d.kind=="handler"?r2r::cli::tr("请求处理"): r2r::cli::tr("一次性")) + std::string(d.editing_spec ? r2r::cli::tr(" [只读]") : ""), 8});
        rows.push_back({r2r::cli::tr("环境"), d.environment.empty() ? r2r::cli::tr("(默认/可选)") : d.environment, 9});
        {
            std::string cj;
            for (size_t i = 0; i < d.compatible.size(); ++i) { if (i) cj += ","; cj += d.compatible[i]; }
            rows.push_back({r2r::cli::tr("适配机型"), cj.empty() ? r2r::cli::tr("(不限)") : cj, 10});
        }
        rows.push_back({r2r::cli::tr("版本 version"), d.version.empty() ? r2r::cli::tr("(必填)") : d.version, 11});
        rows.push_back({r2r::cli::tr("作者 author"), d.author.empty() ? r2r::cli::tr("(必填)") : d.author, 12});
        if (!d.editing_spec)
            rows.push_back({r2r::cli::tr("官方原语"), d.official ? r2r::cli::tr("是（无作者后缀）") : r2r::cli::tr("否（自动追加 __author）"), 13});

        rows.push_back({r2r::cli::tr("接口模板"),d.kind.empty()?r2r::cli::tr("auto（按端口和执行模式选择）"):d.kind,14});
        rows.push_back({r2r::cli::tr("请求契约 request_schema"),d.interface_spec.contains("request_schema")?r2r::cli::tr("已声明 ›"):r2r::cli::tr("(可选) ›"),15});
        rows.push_back({r2r::cli::tr("返回通道 result_channels"),d.interface_spec.contains("result_channels")?r2r::cli::tr("已声明 ›"):r2r::cli::tr("(可选) ›"),16});
        rows.push_back({r2r::cli::tr("配置契约 config_schema"),d.interface_spec.contains("config_schema")?r2r::cli::tr("已声明 ›"):r2r::cli::tr("(可选) ›"),17});
        rows.push_back({"scheduling",d.interface_spec.contains("scheduling")?r2r::cli::tr("已声明 ›"):r2r::cli::tr("(可选) ›"),19});
        rows.push_back({r2r::cli::tr("主动监测方法"),d.monitor?r2r::cli::tr("启用"):r2r::cli::tr("关闭"),18});
        if (sel >= (int)rows.size()) sel = (int)rows.size() - 1;
        draw_fields(rows, sel, [](const auto& row) { return row.label; },
                    [](const auto& row) { return row.value; });

        // Verify Status
        auto errs = validate_draft(d);
        std::printf("\r\n");
        if (errs.empty()) std::printf(r2r::cli::tr("  %s✓ 可生成%s\r\n"), GRN, RST);
        else std::printf("  %s✗ %s%s\r\n", RED, errs.front().c_str(), RST);

        footer(r2r::cli::tr("↑↓ 移动   Enter 编辑   空格 切模式   s 生成   q 取消   ? 帮助"));

        int k = read_key();
        if (k == 'q' || k == KEY_ESC || k == KEY_EOF) {
            // The draft has been filled in to confirm that the blank draft is retreating (without interruption). Avoid slipping q/Esc to discard the newly filled contents.
            bool dirty = !d.id.empty() || !d.summary.empty() || !d.args.empty() ||
                         !d.inputs.empty() || !d.outputs.empty() || !d.emits.empty() ||
                         !d.waits.empty() || d.resident || !d.operation_protocol.empty() || !d.node_requirements.empty() ||
                         !d.environment.empty() || !d.compatible.empty() || !d.kind.empty() || d.monitor || !d.interface_spec.empty();
            if (!dirty) return false;
            int r = choose_cycle(r2r::cli::tr("放弃未生成的原语草稿并退出？"), {r2r::cli::tr("否，继续编辑"), r2r::cli::tr("是，退出")}, 0);
            if (r == 1) return false;
            continue;  // Select "No" or press Esc to cancel → Back to the wizard
        }
        if (k == KEY_UP) { if (sel > 0) sel--; continue; }
        if (k == KEY_DOWN) { if (sel < (int)rows.size() - 1) sel++; continue; }
        if (k == 's') { if (errs.empty()) { prepare_primitive_identity(d); return true; } continue; }
        if (k == '?') {
            header(r2r::cli::tr("帮助"));
            std::fputs(
                r2r::cli::tr("  这个向导收集原语属性，生成一个准确的 Python 骨架：\r\n\r\n"
                "    • 文件名 = ID 把 '.' 换成 '_'\r\n"
                "      （R2R.Vision.Detect → R2R_Vision_Detect.py）\r\n"
                "    • 默认自动追加 __author；author 只能含 ASCII 字母数字\r\n"
                "    • 官方原语可选择不带作者后缀；编辑已有原语保持原 ID\r\n"
                "    • 装饰器 name= 用完整 ID；spec 里不重复写 id/cost（SDK 自动回填）\r\n"
                "    • 自动加 UserPrimitive 别名（加载器强制要求）\r\n"
                "    • 平铺落进 primitives/python 根目录\r\n\r\n"
                "  spec 恒含 inputs/outputs/waits/emits 四字段（未填则为空 []）。\r\n"
                "  全字段可填：参数(名/类型/默认/说明/必填/枚举)、\r\n"
                "  输入输出端口(名/数据格式/说明/必需)、信号(名/说明)、节点要求。\r\n\r\n"
                "  执行模式：一次性 / 持续采集发布 / 常驻操作（READY + 单次结果）。\r\n"
                "  操作模式不要求目标入口、channel 或控制 Stream；未实现时明确失败。\r\n"
                "  edit 只改 spec，不改 execute，因此执行模式锁定，保留协议版本。\r\n"
                "  execute() 里按你实际声明的端口/信号给出对应示例代码。\r\n"
                "  生成后会用 py_compile 校验语法。\r\n"), stdout);
            footer(r2r::cli::tr("按任意键返回"));
            read_key();
            continue;
        }

        int action = rows[sel].action;

        // Same three states for flag/TUI; spec-only editing cannot rewrite lifecycle.
        auto cycle_mode = [&]() {
            if (d.editing_spec) return;
            const bool was_operation=!d.operation_protocol.empty();
            const bool was_resident=d.resident;
            select_primitive_kind(d,"auto");
            if (!was_operation) {
                d.resident=true;
                if(was_resident)d.operation_protocol="r2r.operation.v1";
            }
        };
        if (k == ' ' && action == 8) { cycle_mode(); continue; }
        if (k == ' ' && action == 13) { d.official = !d.official; continue; }
        if (k != KEY_ENTER) continue;

        switch (action) {
            case 0: edit_line(r2r::cli::tr("原语 ID（形如 R2R.类别.名称）"), d.id, r2r::cli::tr("例：R2R.Vision.Detect")); break;
            case 1: edit_double(r2r::cli::tr("Cost 估计成本"), d.cost); break;
            case 2: edit_line(r2r::cli::tr("摘要（一行能力说明）"), d.summary); break;
            case 3: edit_args(d.args); break;
            case 4: edit_ports(d.inputs, /*is_input=*/true); break;
            case 5: edit_ports(d.outputs, /*is_input=*/false); break;
            case 6: {
                int r = choose_cycle(r2r::cli::tr("编辑哪类信号？"), {r2r::cli::tr("emits 发出"), r2r::cli::tr("waits 等待")}, 0);
                if (r == 0) edit_signals(d.emits, r2r::cli::tr("emit 信号（发出）"));
                else if (r == 1) edit_signals(d.waits, r2r::cli::tr("wait 信号（等待）"));
                break;
            }
            case 7: edit_node_reqs(d.node_requirements); break;
            case 18: if(!d.editing_spec)d.monitor=!d.monitor;break;
            case 14: {
                if(d.editing_spec)break;
                const std::vector<std::string> kinds={"auto","execute","handler","stream","arbiter","model-arbiter","replica-stage"};
                auto current=std::find(kinds.begin(),kinds.end(),d.kind.empty()?"auto":d.kind);
                const int r=choose_cycle(r2r::cli::tr("接口模板"),kinds,current==kinds.end()?0:int(current-kinds.begin()));
                if(r>=0)select_primitive_kind(d,kinds[r]);break;
            }
            case 19: {
                auto value=d.interface_spec.value("scheduling",nlohmann::json());edit_contract_json("scheduling",value);
                if(value.is_null())d.interface_spec.erase("scheduling");else d.interface_spec["scheduling"]=value;
                break;
            }
            case 15: case 16: case 17: {
                const auto key=action==15?"request_schema":action==16?"result_channels":"config_schema";
                auto value=d.interface_spec.value(key,nlohmann::json());edit_contract_json(key,value);
                if(value.is_null())d.interface_spec.erase(key);else d.interface_spec[key]=value;
                break;
            }
            case 8: cycle_mode(); break;
            case 9: edit_line(r2r::cli::tr("环境名（对应 venvs/<env>/，空则默认环境）"), d.environment); break;
            case 11: edit_line(r2r::cli::tr("版本 version（必填，如 0.1.0）"), d.version); break;
            case 12: edit_line(d.editing_spec || d.official ? r2r::cli::tr("作者 author（必填）") :
                r2r::cli::tr("作者 author（ASCII 字母数字，如 acme；自动作为 ID 后缀）"), d.author); break;
            case 13: d.official = !d.official; break;
            case 10: {
                // Compatible machine: Comma-separated single line, "Vendor/Product" or "Vendor" (= the manufacturer system).
                std::string cj;
                for (size_t i = 0; i < d.compatible.size(); ++i) { if (i) cj += ","; cj += d.compatible[i]; }
                edit_line(r2r::cli::tr("适配机型（逗号分隔，如 Unitree/G1,AgileX；空=不限）"), cj);
                d.compatible.clear();
                size_t start = 0;
                while (start <= cj.size()) {
                    size_t comma = cj.find(',', start);
                    std::string seg = cj.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
                    size_t b = seg.find_first_not_of(" \t"), e = seg.find_last_not_of(" \t");
                    if (b != std::string::npos && seg[b] != '/') d.compatible.push_back(seg.substr(b, e - b + 1));
                    if (comma == std::string::npos) break;
                    start = comma + 1;
                }
                break;
            }
        }
    }
}

// ===========================================================================
// `r2r new task ' Wizard
// ===========================================================================
namespace {

// An primitive entry scanned.
struct PrimEntry {
    std::string id;
    bool has_spec = false;                       // It's only true that you have __r2r_spec__.
    std::vector<std::string> arg_names;          // spec.args[].name
    std::map<std::string, std::string> arg_defaults;  // Name Default Font Text
    std::map<std::string, std::string> arg_types;     // Name type (yaml quote)
    std::vector<std::string> wait_names;         // spec.waits[].name
    std::vector<std::string> emit_names;         // spec.emits[].name
};

// Document name id: R2R_Vision_Detect.py R2R.Vision.Detect, retained as __acme suffixed by the author.
std::string module_to_id(const std::string& stem) {
    return r2r::core::PrimitiveCatalog::module_to_id(stem);
}

// Removes the R2R. prefix of action id and shows a more compact list of steps.
std::string shortName_action(const std::string& a) {
    if (a.rfind("R2R.", 0) == 0) return a.substr(4);
    return a;
}

// Reverts a json default to the text + record type (for yaml quotation marks).
std::string spec_default_literal(const nlohmann::json& v, std::string& type_out) {
    if (v.is_string())          { type_out = "string"; return v.get<std::string>(); }
    if (v.is_boolean())         { type_out = "bool";   return v.get<bool>() ? "true" : "false"; }
    if (v.is_number_integer())  { type_out = "int";    return std::to_string(v.get<long long>()); }
    if (v.is_number_unsigned()) { type_out = "int";    return std::to_string(v.get<unsigned long long>()); }
    if (v.is_number_float())    { type_out = "float";  return v.dump(); }
    if (v.is_array() || v.is_object()) { type_out = v.is_array() ? "array" : "object"; return v.dump(); }
    type_out = ""; return "";
}

// Discover Python files/packages and native declarations in configured project roots.
std::vector<PrimEntry> scan_primitives(const std::string& primitives_dir) {
    std::vector<PrimEntry> out;
    namespace fs = std::filesystem;
    std::error_code ec;
    if (primitives_dir.empty() || !fs::exists(primitives_dir, ec)) return out;
    std::set<fs::path> directories={fs::weakly_canonical(primitives_dir)};
    r2r::project::ProjectManifest project;std::string project_root;
    if(r2r::project::load_project(primitives_dir,project,project_root)) {
        const auto config=fs::path(project_root)/project.config_rel;
        if(fs::exists(config)) {
            const auto node=YAML::LoadFile(config.string());
            if(node["extensions"]) {
                for(const char* key:{"python_primitive_dir","cpp_primitive_dir"})if(node["extensions"][key])
                    directories.insert(fs::weakly_canonical(config.parent_path()/node["extensions"][key].as<std::string>()));
                const auto environments=node["extensions"]["environments"];
                if(environments && environments.IsSequence())for(const auto& env:environments)if(env["primitive_dir"])
                    directories.insert(fs::weakly_canonical(config.parent_path()/env["primitive_dir"].as<std::string>()));
            }
        }
    }
    for(const auto& directory:directories) {
      if(!fs::is_directory(directory,ec))continue;
      for (const auto& de : fs::directory_iterator(directory, ec)) {
        if (ec) break;
        const auto filename=de.path().filename().string();
        if(filename.rfind("R2R_",0)!=0)continue;
        fs::path source=de.path();std::string stem=filename;
        if(de.is_regular_file() && de.path().extension()==".py")stem=de.path().stem().string();
        else if(de.is_directory() && fs::exists(de.path()/"__init__.py"))source=de.path()/"__init__.py";
        else if(!(de.is_directory() && fs::exists(de.path()/"r2r_package.yaml")))continue;
        PrimEntry e;
        e.id = module_to_id(stem);
        std::string sj;
        if(de.is_directory() && fs::exists(de.path()/"r2r_package.yaml") &&
           YAML::LoadFile((de.path()/"r2r_package.yaml").string())["lang"].as<std::string>("")=="cpp")
            sj=r2r::core::read_native_package(de.path()).manifest.dump();
        else sj=extract_primitive_spec_json(source.string());
        if (!sj.empty() && sj.rfind("ERROR:", 0) != 0) {
            try {
                auto spec = nlohmann::json::parse(sj);
                e.has_spec = true;
                if (spec.contains("id") && spec["id"].is_string()) {
                    e.id = spec["id"].get<std::string>();
                    if (stem.find('@')!=std::string::npos) {
                        const auto version=stem.substr(stem.find('@')+1);
                        if(spec.value("version",std::string())!=version)throw std::runtime_error("directory version differs from declaration");
                        e.id += "@"+version;
                    }
                }
                if (spec.contains("args") && spec["args"].is_array())
                    for (const auto& a : spec["args"]) {
                        if (!a.is_object() || !a.contains("name")) continue;
                        std::string an = a["name"];
                        e.arg_names.push_back(an);
                        std::string t;
                        std::string lit = a.contains("default")
                            ? spec_default_literal(a["default"], t) : "";
                        e.arg_defaults[an] = lit;
                        e.arg_types[an] = a.value("type", t);
                    }
                auto names_of = [&](const char* key, std::vector<std::string>& dst) {
                    if (spec.contains(key) && spec[key].is_array())
                        for (const auto& s : spec[key])
                            if (s.is_object() && s.contains("name")) dst.push_back(s["name"]);
                };
                names_of("waits", e.wait_names);
                names_of("emits", e.emit_names);
            } catch (...) { e.has_spec = false; }
        }
        out.push_back(std::move(e));
      }
    }
    std::sort(out.begin(), out.end(),
              [](const PrimEntry& a, const PrimEntry& b) { return a.id < b.id; });
    return out;
}

// vertical list selector: Move up/ down, Enter select return index, Esc/q cancel return -1.
// More candidates than choose_cycle.
int pick_from_list(const std::string& title,
                   const std::vector<std::string>& items,
                   const std::string& hint = "") {
    if (items.empty()) return -1;
    int sel = 0;
    for (;;) {
        header(title);
        for (int i = 0; i < (int)items.size(); ++i)
            draw_row(sel == i, items[i], "");
        footer(hint.empty() ? r2r::cli::tr("↑↓ 选择   Enter 确认   Esc 取消") : hint);
        int k = read_key();
        if (k == KEY_ESC || k == 'q' || k == KEY_EOF) return -1;
        if (k == KEY_UP) { if (sel > 0) sel--; }
        else if (k == KEY_DOWN) { if (sel < (int)items.size() - 1) sel++; }
        else if (k == KEY_ENTER) return sel;
    }
}

// Edits a step-by-step params (key prefilled from spec, unlocked; revalueable, deleted, custom keys added).
void edit_step_params(TaskStepDraft& s) {
    int sel = 0;
    for (;;) {
        header(r2r::cli::tr("步骤参数 · ") + s.step_id);
        std::vector<std::string> keys;
        for (const auto& [k, v] : s.params) keys.push_back(k);
        int n = (int)keys.size();
        for (int i = 0; i < n; ++i)
            draw_row(sel == i, keys[i], s.params[keys[i]]);
        draw_row(sel == n, r2r::cli::tr("＋ 新增参数"), "");
        footer(r2r::cli::tr("↑↓ 移动   Enter 改值/新增   d 删除   Esc/q 返回"));
        int k = read_key();
        if (k == KEY_ESC || k == 'q' || k == KEY_EOF) return;
        if (k == KEY_UP) { if (sel > 0) sel--; }
        else if (k == KEY_DOWN) { if (sel < n) sel++; }
        else if (k == 'd') { if (sel < n) { s.params.erase(keys[sel]); if (sel > 0) sel--; } }
        else if (k == KEY_ENTER) {
            if (sel == n) {
                std::string nk;
                if (edit_line(r2r::cli::tr("参数名"), nk) && !nk.empty()) {
                    std::string nv;
                    if (edit_line(r2r::cli::tr("参数值（") + nk + "）", nv)) s.params[nk] = nv;
                }
            } else {
                std::string val = s.params[keys[sel]];
                if (edit_line(r2r::cli::tr("参数值（") + keys[sel] + "）", val)) s.params[keys[sel]] = val;
            }
        }
    }
}

// A summary of the current connection of a wait key for the list.
std::string wait_dep_summary(const WaitDep& dep) {
    if (dep.upstreams.empty()) return r2r::cli::tr("(未连接)");
    std::string joiner = dep.use_or ? r2r::cli::tr(" 或 ") : r2r::cli::tr(" 且 ");
    std::string s = "← ";
    for (size_t i = 0; i < dep.upstreams.size(); ++i)
        s += dep.upstreams[i] + (i + 1 < dep.upstreams.size() ? joiner : "");
    return s;
}

// Edits the individual wait key dependency: multiple upstream steps (multi-plus) can be ticked, space cut AND/OR.
void edit_one_wait(WaitDep& dep, const std::string& wname,
                   const std::vector<TaskStepDraft>& all, int self_idx) {
    // Candidate upstream = steps ahead of this step; emits ranks ahead of a signal with the same name.
    std::vector<int> cand;
    for (int j = 0; j < self_idx && j < (int)all.size(); ++j) {
        bool emits_it = std::find(all[j].spec_emit_names.begin(),
                                  all[j].spec_emit_names.end(), wname)
                        != all[j].spec_emit_names.end();
        if (emits_it) cand.push_back(j);
    }
    for (int j = 0; j < self_idx && j < (int)all.size(); ++j) {
        bool emits_it = std::find(all[j].spec_emit_names.begin(),
                                  all[j].spec_emit_names.end(), wname)
                        != all[j].spec_emit_names.end();
        if (!emits_it) cand.push_back(j);
    }
    if (cand.empty()) {
        header(r2r::cli::tr("连接依赖"));
        std::printf(r2r::cli::tr("  没有更早的步骤可连接（依赖只能指向前面的步骤）。\r\n"));
        footer(r2r::cli::tr("按任意键返回")); read_key();
        return;
    }
    auto has_up = [&](const std::string& id) {
        return std::find(dep.upstreams.begin(), dep.upstreams.end(), id) != dep.upstreams.end();
    };
    int sel = 0;
    for (;;) {
        header(r2r::cli::tr("连接 waits『") + wname + r2r::cli::tr("』← 上游（可多选）"));
        for (int i = 0; i < (int)cand.size(); ++i) {
            int j = cand[i];
            bool on = has_up(all[j].step_id);
            bool emits_it = std::find(all[j].spec_emit_names.begin(),
                                      all[j].spec_emit_names.end(), wname)
                            != all[j].spec_emit_names.end();
            std::string label = std::string(on ? "[X] " : "[ ] ") + all[j].step_id
                              + (emits_it ? "  (emits " + wname + ")" : "");
            draw_row(sel == i, label, "");
        }
        // Grouping approach line (meaning only upstream)
        std::string mode = dep.use_or ? r2r::cli::tr("OR（任一满足）") : r2r::cli::tr("AND（全满足）");
        draw_row(sel == (int)cand.size(), r2r::cli::tr("组合方式"), mode + (dep.upstreams.size() > 1 ? "" : r2r::cli::tr("（单上游时无关）")));
        footer(r2r::cli::tr("↑↓ 移动   Enter/空格 勾选   ←→ 切 AND/OR   Esc/q 完成"));
        int k = read_key();
        if (k == KEY_ESC || k == 'q' || k == KEY_EOF) return;
        if (k == KEY_UP) { if (sel > 0) sel--; }
        else if (k == KEY_DOWN) { if (sel < (int)cand.size()) sel++; }
        else if (k == KEY_LEFT || k == KEY_RIGHT) { dep.use_or = !dep.use_or; }
        else if (k == KEY_ENTER || k == ' ') {
            if (sel == (int)cand.size()) { dep.use_or = !dep.use_or; continue; }
            const std::string& id = all[cand[sel]].step_id;
            if (has_up(id))
                dep.upstreams.erase(std::remove(dep.upstreams.begin(), dep.upstreams.end(), id),
                                    dep.upstreams.end());
            else
                dep.upstreams.push_back(id);
        }
    }
}

// Edit one step dependency (sign name cascade): Each wait name in the primitive is declared to be one or more upstream steps.
void edit_step_deps(TaskStepDraft& s, const std::vector<TaskStepDraft>& all, int self_idx) {
    if (s.spec_wait_names.empty()) {
        header(r2r::cli::tr("步骤依赖"));
        std::printf(r2r::cli::tr("  该原语未声明 waits 信号，无需连接依赖。\r\n"));
        footer(r2r::cli::tr("按任意键返回"));
        read_key();
        return;
    }
    int sel = 0;
    for (;;) {
        header(r2r::cli::tr("步骤依赖 · ") + s.step_id + r2r::cli::tr("（下游 waits ← 上游 step）"));
        int n = (int)s.spec_wait_names.size();
        for (int i = 0; i < n; ++i) {
            const std::string& w = s.spec_wait_names[i];
            std::string cur = r2r::cli::tr("(未连接)");
            if (auto it = s.waits.find(w); it != s.waits.end()) cur = wait_dep_summary(it->second);
            draw_row(sel == i, "waits: " + w, cur);
        }
        footer(r2r::cli::tr("↑↓ 选择   Enter 连接上游(可多选)   d 全断开   Esc/q 返回"));
        int k = read_key();
        if (k == KEY_ESC || k == 'q' || k == KEY_EOF) return;
        if (k == KEY_UP) { if (sel > 0) sel--; }
        else if (k == KEY_DOWN) { if (sel < n - 1) sel++; }
        else if (k == 'd') { s.waits.erase(s.spec_wait_names[sel]); }
        else if (k == KEY_ENTER) {
            const std::string& wname = s.spec_wait_names[sel];
            WaitDep& dep = s.waits[wname];  // _Other Organiser
            edit_one_wait(dep, wname, all, self_idx);
            if (dep.upstreams.empty()) s.waits.erase(wname);  // There's no choice to go upstream.
        }
    }
}

// Edit a step (select the primitive → prefill → change step_id/role/params/ depends).
// catalog for primitive; all/self_idx for dependent cascade recognition upstream. Returning to false means relinquishing the addition.
bool edit_task_step(TaskStepDraft& s, const std::vector<PrimEntry>& catalog,
                    const std::vector<TaskStepDraft>& all, int self_idx, bool is_new, bool operations = false) {
    // A new step: to begin with the primitive.
    if (is_new || s.action.empty()) {
        std::vector<std::string> ids;
        for (const auto& e : catalog) ids.push_back(e.id + (e.has_spec ? "" : r2r::cli::tr("  (无 spec)")));
        if (ids.empty()) {
            header(r2r::cli::tr("选择原语"));
            std::printf(r2r::cli::tr("  原语目录里没有可用的原语（未找到 R2R_*.py）。\r\n"));
            footer(r2r::cli::tr("按任意键返回")); read_key();
            return false;
        }
        int r = pick_from_list(r2r::cli::tr("为这一步选择原语"), ids);
        if (r < 0) return false;
        const PrimEntry& e = catalog[r];
        s.action = e.id;
        // Prefills params (key =spec.args name, value = default) and records the type.
        s.params.clear(); s.param_types.clear();
        for (const auto& an : e.arg_names) {
            s.params[an] = e.arg_defaults.count(an) ? e.arg_defaults.at(an) : "";
            if (e.arg_types.count(an)) s.param_types[an] = e.arg_types.at(an);
        }
        s.spec_wait_names = e.wait_names;
        s.spec_emit_names = e.emit_names;
        if (s.step_id.empty()) s.step_id = "step" + std::to_string(self_idx + 1);
    }

    int sel = 0;
    for (;;) {
        header(r2r::cli::tr("编辑步骤 · ") + (s.step_id.empty() ? r2r::cli::tr("(未命名)") : s.step_id));
        draw_row(sel == 0, "step_id", s.step_id.empty() ? r2r::cli::tr("(必填)") : s.step_id);
        draw_row(sel == 1, r2r::cli::tr("原语 action"), s.action);
        draw_row(sel == 2, "role", operations ? r2r::cli::tr("(operations 不使用)") : s.role);
        draw_row(sel == 3, r2r::cli::tr("参数"), "(" + std::to_string(s.params.size()) + ") ›");
        {
            std::string dv = operations ? r2r::cli::tr("(顺序由 operations.steps 决定)") : s.waits.empty() ? r2r::cli::tr("(无) ›")
                            : "(" + std::to_string(s.waits.size()) + r2r::cli::tr(" 连接) ›");
            draw_row(sel == 4, r2r::cli::tr("依赖 waits"), dv);
        }
        draw_row(sel==5,r2r::cli::tr("输入端口绑定"),s.inputs.empty()?r2r::cli::tr("(无) ›"):r2r::cli::tr("已绑定 ›"));
        draw_row(sel==6,r2r::cli::tr("输出端口绑定"),s.outputs.empty()?r2r::cli::tr("(无) ›"):r2r::cli::tr("已绑定 ›"));
        draw_row(sel==7,r2r::cli::tr("后台运行"),s.background?r2r::cli::tr("是"):r2r::cli::tr("否"));
        draw_row(sel==8,r2r::cli::tr("调用方式"),s.service_owner?r2r::cli::tr("声明共享服务"):!s.service.empty()?r2r::cli::tr("调用共享服务"):r2r::cli::tr("普通 action"));
        draw_row(sel==9,r2r::cli::tr("服务名称"),s.service_owner?s.step_id:s.service.empty()?r2r::cli::tr("(调用服务时填写)"):s.service);
        draw_row(sel==10,r2r::cli::tr("本次请求 request"),s.request.empty()?r2r::cli::tr("(可选) ›"):r2r::cli::tr("已填写 ›"));
        draw_row(sel==11,r2r::cli::tr("服务调度 scheduling"),s.service_owner?(s.scheduling.empty()?r2r::cli::tr("(可选) ›"):s.scheduling.dump()):r2r::cli::tr("(声明共享服务时填写)"));
        footer(r2r::cli::tr("↑↓ 移动   Enter 编辑   Esc/q 完成"));
        int k = read_key();
        if (k == KEY_ESC || k == 'q' || k == KEY_EOF) return true;
        if (k == KEY_UP) { if (sel > 0) sel--; }
        else if (k == KEY_DOWN) { if (sel < 11) sel++; }
        else if (k == KEY_ENTER) {
            switch (sel) {
                case 0: edit_line(r2r::cli::tr("步骤 ID（唯一，如 step1）"), s.step_id); break;
                case 1: {  // Exchange of primitives: Re-select and refill
                    std::vector<std::string> ids;
                    for (const auto& e : catalog) ids.push_back(e.id + (e.has_spec ? "" : r2r::cli::tr("  (无 spec)")));
                    int r = pick_from_list(r2r::cli::tr("重新选择原语（会重填参数/信号）"), ids);
                    if (r >= 0) {
                        const PrimEntry& e = catalog[r];
                        s.action = e.id;
                        s.params.clear(); s.param_types.clear();
                        for (const auto& an : e.arg_names) {
                            s.params[an] = e.arg_defaults.count(an) ? e.arg_defaults.at(an) : "";
                            if (e.arg_types.count(an)) s.param_types[an] = e.arg_types.at(an);
                        }
                        s.spec_wait_names = e.wait_names;
                        s.spec_emit_names = e.emit_names;
                        s.waits.clear();
                    }
                    break;
                }
                case 2: if (!operations) edit_line(r2r::cli::tr("role（引用 roles 里的 id）"), s.role); break;
                case 3: edit_step_params(s); break;
                case 4: if (!operations) edit_step_deps(s, all, self_idx); break;
                case 5: edit_contract_json(r2r::cli::tr("输入端口映射"),s.inputs);if(s.inputs.is_null())s.inputs=nlohmann::json::object();break;
                case 6: edit_contract_json(r2r::cli::tr("输出端口映射"),s.outputs);if(s.outputs.is_null())s.outputs=nlohmann::json::object();break;
                case 7: s.background=!s.background;break;
                case 8: {
                    if(operations)break;
                    const int r=choose_cycle(r2r::cli::tr("调用方式"),{r2r::cli::tr("普通 action"),r2r::cli::tr("声明共享服务"),r2r::cli::tr("调用共享服务")},s.service_owner?1:!s.service.empty()?2:0);
                    if(r>=0){s.service_owner=r==1;if(r!=1)s.scheduling=nlohmann::json::object();if(r!=2)s.service.clear();else {if(s.service.empty())s.service="service";s.params.clear();s.param_types.clear();}}
                    break;
                }
                case 9: if(!operations){if(s.service_owner)edit_line(r2r::cli::tr("服务名称"),s.step_id);else edit_line(r2r::cli::tr("被调用服务名称（需先声明）"),s.service);}break;
                case 11: if(!operations && s.service_owner){edit_contract_json(r2r::cli::tr("服务调度 scheduling"),s.scheduling);if(s.scheduling.is_null())s.scheduling=nlohmann::json::object();}break;
                case 10: if(!operations){edit_contract_json(r2r::cli::tr("本次请求 request"),s.request);if(s.request.is_null())s.request=nlohmann::json::object();}break;
            }
        }
    }
}

// step list submenu.
void edit_task_steps(TaskDraft& d, const std::vector<PrimEntry>& catalog) {
    int sel = 0;
    for (;;) {
        header(r2r::cli::tr("步骤列表"));
        int n = (int)d.steps.size();
        for (int i = 0; i < n; ++i) {
            std::string v = shortName_action(d.steps[i].action);
            if (!d.steps[i].waits.empty()) v += "  ⟵ " + std::to_string(d.steps[i].waits.size());
            draw_row(sel == i, d.steps[i].step_id.empty() ? r2r::cli::tr("(未命名)") : d.steps[i].step_id, v);
        }
        draw_row(sel == n, r2r::cli::tr("＋ 新增步骤"), "");
        footer(r2r::cli::tr("↑↓ 移动   Enter 编辑/新增   d 删除   Esc/q 返回"));
        int k = read_key();
        if (k == KEY_ESC || k == 'q' || k == KEY_EOF) return;
        if (k == KEY_UP) { if (sel > 0) sel--; }
        else if (k == KEY_DOWN) { if (sel < n) sel++; }
        else if (k == 'd') { if (sel < n) { d.steps.erase(d.steps.begin() + sel); if (sel > 0) sel--; } }
        else if (k == KEY_ENTER) {
            if (sel == n) {
                TaskStepDraft s;
                if (edit_task_step(s, catalog, d.steps, n, /*is_new=*/true, d.operations) && !s.action.empty())
                    d.steps.push_back(s);
            } else {
                edit_task_step(d.steps[sel], catalog, d.steps, sel, /*is_new=*/false, d.operations);
            }
        }
    }
}

}  // namespace

bool run_task_wizard(TaskDraft& d, const std::string& primitives_dir) {
    RawMode raw;
    if (!raw.ok) {
        std::cerr << r2r::cli::tr("无法进入终端原始模式，请改用 flag 形式。\n");
        return false;
    }
    // Sweep the primitive catalogue (possibly slow: extract spec from the interpreter on a case-by-case basis), with a hint.
    {
        clear_screen();
        std::printf(r2r::cli::tr("\r\n  正在扫描原语目录并读取 spec…\r\n  %s\r\n"), primitives_dir.c_str());
        std::fflush(stdout);
    }
    std::vector<PrimEntry> catalog = scan_primitives(primitives_dir);

    int sel = 0;
    for (;;) {
        header(r2r::cli::tr("R2R 新建任务"));
        std::vector<std::pair<std::string, std::string>> rows;
        rows.push_back({r2r::cli::tr("任务 ID"), d.id.empty() ? r2r::cli::tr("(必填)") : d.id});
        rows.push_back({r2r::cli::tr("任务名"), d.name.empty() ? r2r::cli::tr("(可选)") : d.name});
        rows.push_back({r2r::cli::tr("步骤"), "(" + std::to_string(d.steps.size()) + ") ›"});
        rows.push_back({r2r::cli::tr("任务模式"), d.operations ? r2r::cli::tr("常驻操作 (operations)") : d.task_template=="dag"?r2r::cli::tr("有限 DAG"):d.task_template});
        rows.push_back({r2r::cli::tr("仲裁器"),d.arbitrators.empty()?r2r::cli::tr("(可选) ›"):r2r::cli::tr("已声明 ›")});
        rows.push_back({r2r::cli::tr("组合服务定义"),d.service_definitions.empty()?r2r::cli::tr("(可选) ›"):r2r::cli::tr("已声明 ›")});
        rows.push_back({r2r::cli::tr("数据源 / 外部接口"),d.data_sources.empty()?r2r::cli::tr("(可选) ›"):r2r::cli::tr("已声明 ›")});
        rows.push_back({r2r::cli::tr("公共请求契约"),d.flow_schema.is_null()?r2r::cli::tr("(组合模板使用) ›"):r2r::cli::tr("已声明 ›")});
        rows.push_back({r2r::cli::tr("公开结果映射"),d.flow_result.is_null()?r2r::cli::tr("(组合模板使用) ›"):r2r::cli::tr("已声明 ›")});
        rows.push_back({r2r::cli::tr("任务输入"),d.input.empty()?r2r::cli::tr("(可选) ›"):r2r::cli::tr("已填写 ›")});
        rows.push_back({r2r::cli::tr("意图归属"),d.intent_bindings.empty()?r2r::cli::tr("(单仲裁器自动绑定) ›"):r2r::cli::tr("已绑定 ›")});
        draw_fields(rows, sel, [](const auto& row) { return row.first; },
                    [](const auto& row) { return row.second; });

        std::printf(r2r::cli::tr("\r\n  原语目录：%s（%zu 个原语）\r\n"),
                    primitives_dir.empty() ? r2r::cli::tr("(未定位)") : primitives_dir.c_str(), catalog.size());

        auto errs = validate_task_draft(d);
        if (errs.empty()) std::printf(r2r::cli::tr("  %s✓ 可生成%s\r\n"), GRN, RST);
        else std::printf("  %s✗ %s%s\r\n", RED, errs.front().c_str(), RST);

        footer(r2r::cli::tr("↑↓ 移动   Enter 编辑   s 生成   q 取消"));
        int k = read_key();
        if (k == 'q' || k == KEY_ESC || k == KEY_EOF) {
            bool dirty = !d.id.empty() || !d.name.empty() || !d.steps.empty() ||
                         d.task_template != "dag" || d.operations || !d.arbitrators.empty() ||
                         !d.service_definitions.empty() || !d.data_sources.empty() ||
                         !d.flow_schema.is_null() || !d.flow_result.is_null() ||
                         !d.input.empty() || !d.intent_bindings.empty();
            if (!dirty) return false;
            int r = choose_cycle(r2r::cli::tr("放弃未生成的任务草稿并退出？"), {r2r::cli::tr("否，继续编辑"), r2r::cli::tr("是，退出")}, 0);
            if (r == 1) return false;
            continue;
        }
        if (k == KEY_UP) { if (sel > 0) sel--; continue; }
        if (k == KEY_DOWN) { if (sel < (int)rows.size() - 1) sel++; continue; }
        if (k == 's') { if (errs.empty()) return true; continue; }
        if (k != KEY_ENTER) continue;

        switch (sel) {
            case 0: edit_line(r2r::cli::tr("任务 ID（用作文件名 <id>_tasks.yaml）"), d.id, r2r::cli::tr("例：patrol_and_detect")); break;
            case 1: edit_line(r2r::cli::tr("任务名（展示用，可留空）"), d.name); break;
            case 2: edit_task_steps(d, catalog); break;
            case 3: {
                const int r=choose_cycle(r2r::cli::tr("任务模板"),{r2r::cli::tr("有限 DAG"),r2r::cli::tr("共享请求服务"),r2r::cli::tr("多步骤组合服务"),r2r::cli::tr("对话仲裁"),r2r::cli::tr("常驻操作 (operations)")},d.operations?4:d.task_template=="service"?1:d.task_template=="composed-service"?2:d.task_template=="arbitration"?3:0);
                if(r>=0){d.operations=r==4;d.task_template=r==1?"service":r==2?"composed-service":r==3?"arbitration":"dag";}
                break;
            }
            case 4: edit_contract_json(r2r::cli::tr("具名仲裁器定义"),d.arbitrators);if(d.arbitrators.is_null())d.arbitrators=nlohmann::json::object();break;
            case 5: edit_contract_json(r2r::cli::tr("组合服务定义"),d.service_definitions);if(d.service_definitions.is_null())d.service_definitions=nlohmann::json::object();break;
            case 6: edit_contract_json(r2r::cli::tr("数据源定义"),d.data_sources);if(d.data_sources.is_null())d.data_sources=nlohmann::json::object();break;
            case 7: edit_contract_json("request_schema",d.flow_schema);break;
            case 8: edit_contract_json("result",d.flow_result);break;
            case 9: edit_contract_json("input",d.input);if(d.input.is_null())d.input=nlohmann::json::object();break;
            case 10: {
                nlohmann::json value=d.intent_bindings;edit_contract_json(r2r::cli::tr("步骤 ID 到仲裁器名称的映射"),value);
                try {if(value.is_null())d.intent_bindings.clear();else d.intent_bindings=value.get<std::map<std::string,std::string>>();}
                catch(const std::exception& error){std::printf(r2r::cli::tr("\r\n%s\r\n按任意键返回"),error.what());read_key();}
                break;
            }
        }
    }
}

namespace {
std::vector<std::string> resource_packages(const std::string& project_root) {
    namespace fs=std::filesystem;
    std::vector<std::string> packages;
    if(project_root.empty()) return packages;
    std::error_code ec;
    for(const auto& subtree:{fs::path(project_root)/"primitives",fs::path(project_root)/"venvs"}) {
        if(!fs::is_directory(subtree,ec)) continue;
        fs::recursive_directory_iterator it(subtree,fs::directory_options::skip_permission_denied,ec),end;
        for(;it!=end;it.increment(ec)) {
            if(ec) {ec.clear();continue;}
            if(it.depth()>3) {it.disable_recursion_pending();continue;}
            if(it->is_directory(ec)&&it->path().filename().string().rfind("R2R_",0)==0&&
               fs::is_regular_file(it->path()/"r2r_package.yaml",ec)) {
                packages.push_back(it->path().string());it.disable_recursion_pending();
            }
        }
    }
    std::sort(packages.begin(),packages.end());return packages;
}
void select_resource_package(std::string& value,const std::string& project_root) {
    auto packages=resource_packages(project_root);
    int selected=0;
    for(;;) {
        header(r2r::cli::tr("选择原语包目录"));
        for(int i=0;i<(int)packages.size();++i) draw_row(selected==i,std::filesystem::path(packages[i]).filename().string(),packages[i]);
        draw_row(selected==(int)packages.size(),r2r::cli::tr("手动输入目录"),value);
        footer(r2r::cli::tr("↑↓ 选择   Enter 确认   Esc 返回"));
        int key=read_key();
        if(key==KEY_ESC||key==KEY_EOF||key=='q') return;
        if(key==KEY_UP&&selected>0) --selected;
        if(key==KEY_DOWN&&selected<(int)packages.size()) ++selected;
        if(key==KEY_ENTER) {
            if(selected<(int)packages.size()) value=packages[selected];
            else {
                auto edited=value;
                if(edit_line(r2r::cli::tr("原语包目录（包含 r2r_package.yaml）"),edited)&&!edited.empty()) {
                    auto path=std::filesystem::path(edited);
                    if(path.is_relative()&&!project_root.empty()) path=std::filesystem::path(project_root)/path;
                    value=path.lexically_normal().string();
                }
            }
            return;
        }
    }
}
}

bool run_resource_wizard(ResourceDraft& d,const std::string& project_root) {
    RawMode raw;
    if(!raw.ok) {std::cerr<<r2r::cli::tr("资源向导需要终端，请改用命令行参数。\n");return false;}
    bool embedded=!d.package_dir.empty();
    std::string package=d.package_dir;
    std::string message;
    int selected=0;
    for(;;) {
        d.package_dir=embedded?package:"";
        header(r2r::cli::tr("R2R 新建资源包"));
        std::vector<std::pair<std::string,std::string>> rows={
            {r2r::cli::tr("资源名称"),d.name.empty()?r2r::cli::tr("(必填)"):d.name},
            {r2r::cli::tr("保存方式"),embedded?r2r::cli::tr("嵌入原语包"):r2r::cli::tr("独立共享资源（多个原语可引用）")},
            {embedded?r2r::cli::tr("原语包目录"):r2r::cli::tr("共享资源根目录"),embedded?(package.empty()?r2r::cli::tr("(请选择)"):package):d.root},
            {r2r::cli::tr("资源类型"),d.kind},{r2r::cli::tr("资源版本"),d.version},
            {r2r::cli::tr("源文件/目录"),d.source.empty()?r2r::cli::tr("(留空生成 JSON 配置骨架)"):d.source},
            {r2r::cli::tr("加载器"),d.loader.empty()?r2r::cli::tr("(自动：骨架 json / 文件 bytes)"):d.loader},
            {r2r::cli::tr("加载选项"),d.options.dump()},{r2r::cli::tr("估算成本"),std::to_string(d.cost)},
            {r2r::cli::tr("覆盖本版本"),d.force?r2r::cli::tr("是（仅匹配身份的资源目录）"):r2r::cli::tr("否")}};
        for(int i=0;i<(int)rows.size();++i) draw_row(selected==i,rows[i].first,rows[i].second);
        std::printf(r2r::cli::tr("\r\n  目标目录：%s\r\n"),resource_destination(d).c_str());
        std::printf(r2r::cli::tr("  独立资源使用 bundle://，按 resource.json 定位，可由不同原语读取。\r\n"));
        auto error=embedded&&package.empty()?r2r::cli::tr("请选择原语包目录"):validate_resource_draft(d);
        if(!message.empty()) std::printf("  %s%s%s\r\n",RED,message.c_str(),RST);
        else if(!error.empty()) std::printf("  %s%s%s\r\n",RED,error.c_str(),RST);
        else std::printf(r2r::cli::tr("  %s✓ 可生成%s\r\n"),GRN,RST);
        footer(r2r::cli::tr("↑↓ 移动   Enter 编辑   s 生成   q 取消"));
        int key=read_key();
        if(key=='q'||key==KEY_ESC||key==KEY_EOF) return false;
        if(key==KEY_UP&&selected>0) --selected;
        if(key==KEY_DOWN&&selected<(int)rows.size()-1) ++selected;
        if(key=='s') {
            if(!error.empty()) continue;
            try {
                header(r2r::cli::tr("正在生成资源包"));
                footer(r2r::cli::tr("复制资源并计算摘要，请等待…"));
                auto path=write_resource(d);
                header(r2r::cli::tr("资源包已生成"));
                std::printf("  %s\r\n",path.c_str());
                std::printf(r2r::cli::tr("  资源描述、摘要和接入说明已写入。\r\n"));
                footer(r2r::cli::tr("按任意键返回"));read_key();return true;
            } catch(const std::exception& e) {message=e.what();}
            continue;
        }
        if(key!=KEY_ENTER) continue;
        message.clear();
        switch(selected) {
            case 0: edit_line(r2r::cli::tr("资源名称"),d.name,r2r::cli::tr("ASCII 字母数字开头，可含 . _ -"));break;
            case 1: {
                auto mode=choose_cycle(r2r::cli::tr("资源保存方式"),{r2r::cli::tr("独立共享资源"),r2r::cli::tr("嵌入原语包")},embedded?1:0);
                if(mode>=0) embedded=mode==1;
                break;
            }
            case 2:
                if(embedded) select_resource_package(package,project_root);
                else {
                    auto root=d.root;
                    if(edit_line(r2r::cli::tr("共享资源根目录"),root)&&!root.empty()) {
                        auto path=std::filesystem::path(root);
                        if(path.is_relative()&&!project_root.empty()) path=std::filesystem::path(project_root)/path;
                        d.root=path.lexically_normal().string();
                    }
                }
                break;
            case 3: edit_line(r2r::cli::tr("资源类型 kind"),d.kind);break;
            case 4: edit_line(r2r::cli::tr("资源版本 version"),d.version);break;
            case 5: {
                auto source=d.source;
                if(edit_line(r2r::cli::tr("源文件或目录（留空生成骨架）"),source)) {
                    auto path=std::filesystem::path(source);
                    if(!source.empty()&&path.is_relative()&&!project_root.empty()) path=std::filesystem::path(project_root)/path;
                    d.source=source.empty()?"":path.lexically_normal().string();
                }
                break;
            }
            case 6: edit_line(r2r::cli::tr("加载器名称（目录须指定自定义加载器）"),d.loader);break;
            case 7: {
                auto options=d.options.dump();
                if(edit_line(r2r::cli::tr("加载选项 JSON 对象"),options,r2r::cli::tr("例：{\"device\":\"cuda:0\"}"))) {
                    try {
                        auto parsed=nlohmann::json::parse(options);
                        if(!parsed.is_object()) throw std::runtime_error(r2r::cli::tr("加载选项必须为 JSON 对象"));
                        d.options=std::move(parsed);
                    } catch(const std::exception& e) {message=e.what();}
                }
                break;
            }
            case 8: {
                auto cost=std::to_string(d.cost);
                if(edit_line(r2r::cli::tr("资源估算成本（非负整数）"),cost)) {
                    try {
                        size_t used=0;auto value=std::stoull(cost,&used);
                        if(used!=cost.size()||cost.empty()||cost.find_first_not_of("0123456789")!=std::string::npos||value>INT64_MAX)
                            throw std::runtime_error(r2r::cli::tr("成本须为 0..2^63-1 整数"));
                        d.cost=value;
                    } catch(const std::exception& e) {message=e.what();}
                }
                break;
            }
            case 9: d.force=toggle_bool(r2r::cli::tr("覆盖匹配的本版本资源？"),d.force);break;
        }
    }
}

// ===========================================================================
// `r2r project` menuconfig Project Wizard (Re-use the TUI helper + original / task guide for this document)
// Defines the helper inside r2r::scaffold for access to anonymous namespace; external
// r2r::project::run_project_wizard Bore Envelope (end of this document) is forwarded.
// ===========================================================================
namespace {

namespace fs = std::filesystem;

// Number of R2R_*.py numbers in one directory.
int count_primitives(const std::string& dir) {
    int n = 0; std::error_code ec;
    if (!fs::exists(dir, ec)) return 0;
    for (const auto& de : fs::directory_iterator(dir, ec))
        if (de.is_regular_file() && de.path().extension() == ".py" &&
            de.path().stem().string().rfind("R2R_", 0) == 0) ++n;
    return n;
}

// Read and merge the tasks sequence so an empty `tasks: []` remains valid.
int count_tasks(const fs::path& path) {
    if(!fs::exists(path))return 0;
    const auto doc=YAML::LoadFile(path.string());
    return doc["tasks"] && doc["tasks"].IsSequence()?static_cast<int>(doc["tasks"].size()):0;
}

void append_task_to_yaml(const fs::path& path,const std::string& task_doc) {
    fs::create_directories(path.parent_path());
    const bool existed=fs::exists(path);
    const auto previous=existed?r2r::cli::read_text(path):std::string();
    auto doc=existed?YAML::Load(previous):YAML::Node(YAML::NodeType::Map);
    if(!doc["tasks"] || doc["tasks"].IsNull())doc["tasks"]=YAML::Node(YAML::NodeType::Sequence);
    if(!doc["tasks"].IsSequence())throw std::runtime_error("tasks must be a sequence");
    const auto generated=YAML::Load(task_doc);
    for(const auto& next:generated["tasks"]) {
        for(const auto& old:doc["tasks"])if(old["id"].as<std::string>()==next["id"].as<std::string>())
            throw std::runtime_error("task ID already exists: "+next["id"].as<std::string>());
        doc["tasks"].push_back(next);
    }
    r2r::cli::atomic_write(path,YAML::Dump(doc)+"\n");
    try {
        for(const auto& task:generated["tasks"])r2r::project::register_generated_task(path.string(),task["id"].as<std::string>());
    } catch(...) {
        if(existed)r2r::cli::atomic_write(path,previous);else fs::remove(path);
        throw;
    }
}

// network submenu.
void edit_project_network(r2r::project::ProjectManifest& p) {
    // Edit Zenoh pamphlet fields: mode, connect, listen.
    int sel = 0;
    const int last = 6;
    for (;;) {
        header(r2r::cli::tr("网络设置"));
        draw_row(sel == 0, "interface_ip", p.interface_ip);
        draw_row(sel == 1, r2r::cli::tr("zenoh 模式"), p.zenoh_mode == "client" ? r2r::cli::tr("client（只连 connect）") : r2r::cli::tr("peer（对等发现）"));
        draw_row(sel == 2, r2r::cli::tr("connect 主动连接"), p.zenoh_connect.empty() ? r2r::cli::tr("(无)") : r2r::project::join_csv(p.zenoh_connect));
        draw_row(sel == 3, r2r::cli::tr("listen 显式监听"), p.zenoh_listen.empty() ? r2r::cli::tr("(只监听 interface_ip)") : r2r::project::join_csv(p.zenoh_listen));
        draw_row(sel == 4, r2r::cli::tr("zenoh 端口"), std::to_string(p.zenoh_port));
        draw_row(sel == 5, r2r::cli::tr("可视化端口"), std::to_string(p.vis_port));
        draw_row(sel == 6, r2r::cli::tr("socket 路径"), p.socket_path.empty() ? r2r::cli::tr("(默认 /tmp/r2r_<名>.sock)") : p.socket_path);
        auto errs = r2r::project::validate_network(p);
        std::printf("\r\n");
        if (errs.empty()) std::printf(r2r::cli::tr("  %s✓ 网络配置有效%s\r\n"), GRN, RST);
        else for (const auto& e : errs) std::printf("  %s✗ %s%s\r\n", RED, e.c_str(), RST);
        std::printf(r2r::cli::tr("\r\n  机器人经算力设备接入：机器人 client + connect 算力设备有线口；\r\n"
                    "  算力设备 peer + listen 两个网口 + connect 对端算力设备。\r\n"));
        footer(r2r::cli::tr("↑↓ 选择   Enter 编辑   空格 切模式   Esc/q 返回"));
        int k = read_key();
        if (k == KEY_ESC || k == 'q' || k == KEY_EOF) return;
        if (k == KEY_UP) { if (sel > 0) sel--; continue; }
        if (k == KEY_DOWN) { if (sel < last) sel++; continue; }
        if (k == ' ' && sel == 1) { p.zenoh_mode = (p.zenoh_mode == "client") ? "peer" : "client"; continue; }
        if (k != KEY_ENTER) continue;
        std::string v;
        switch (sel) {
            case 0: edit_line(r2r::cli::tr("interface_ip（auto | 具体IP | 网段）"), p.interface_ip); break;
            case 1: {
                int r = choose_cycle(r2r::cli::tr("zenoh 模式"), {"peer", "client"}, p.zenoh_mode == "client" ? 1 : 0);
                if (r >= 0) p.zenoh_mode = r == 1 ? "client" : "peer";
                break;
            }
            case 2: v = r2r::project::join_csv(p.zenoh_connect);
                    if (edit_line(r2r::cli::tr("connect（逗号分隔，如 tcp/10.10.1.1:7447）"), v)) p.zenoh_connect = r2r::project::split_csv(v);
                    break;
            case 3: v = r2r::project::join_csv(p.zenoh_listen);
                    if (edit_line(r2r::cli::tr("listen（逗号分隔 IP 或端点，须含 interface_ip；空=旧行为）"), v)) p.zenoh_listen = r2r::project::split_csv(v);
                    break;
            case 4: v = std::to_string(p.zenoh_port);
                    if (edit_line(r2r::cli::tr("zenoh 监听端口"), v)) p.zenoh_port = std::atoi(v.c_str()); break;
            case 5: v = std::to_string(p.vis_port);
                    if (edit_line(r2r::cli::tr("可视化端口"), v)) p.vis_port = std::atoi(v.c_str()); break;
            case 6: edit_line(r2r::cli::tr("daemon socket 路径（留空=默认）"), p.socket_path); break;
        }
    }
}

// primitive implementation Menu: A column with a new + (repeated run_primitive_wizard + write_primitive) already exists.
void edit_project_primitives(const std::string& prim_dir) {
    std::error_code ec;
    fs::create_directories(prim_dir, ec);
    int sel = 0;
    for (;;) {
        header(r2r::cli::tr("能力与原语（") + prim_dir + "）");
        std::vector<std::string> names;
        for (const auto& de : fs::directory_iterator(prim_dir, ec))
            if(de.path().filename().string().rfind("R2R_",0)==0 &&
               ((de.is_regular_file() && de.path().extension()==".py") ||
                (de.is_directory() && fs::exists(de.path()/"__init__.py"))))
                names.push_back(de.path().filename().string());
        std::sort(names.begin(), names.end());
        for (int i = 0; i < (int)names.size(); ++i) draw_row(sel == i, names[i], "");
        draw_row(sel == (int)names.size(), r2r::cli::tr("＋ 新建原语（向导）"), "");
        footer(r2r::cli::tr("↑↓ 移动   Enter 新建   Esc/q 返回   （改已有：r2r edit primitive <文件>）"));
        int k = read_key();
        if (k == KEY_ESC || k == 'q' || k == KEY_EOF) return;
        if (k == KEY_UP) { if (sel > 0) sel--; }
        else if (k == KEY_DOWN) { if (sel < (int)names.size()) sel++; }
        else if (k == KEY_ENTER) {
            if (sel == (int)names.size()) {
                PrimitiveDraft d;
                fill_default_metadata(d);
                if (run_primitive_wizard(d) && !d.id.empty())
                    write_primitive(d, prim_dir, /*force=*/false);
            }
            // Already selected: this version is read-only (editing r2r edit primitive, avoiding error execute).
        }
    }
}

// Task submenu: Column number of + new (reuse run_task_wizard, add tasks.yaml).
void edit_project_tasks(const fs::path& tasks_yaml, const std::string& prim_dir) {
    for (;;) {
        header(r2r::cli::tr("任务"));
        int n = count_tasks(tasks_yaml);
        draw_row(true, r2r::cli::tr("当前任务数"), std::to_string(n));
        std::printf("\r\n");
        footer(r2r::cli::tr("Enter 新建任务（向导）   Esc/q 返回"));
        int k = read_key();
        if (k == KEY_ESC || k == 'q' || k == KEY_EOF) return;
        if (k == KEY_ENTER) {
            TaskDraft t;
            if (run_task_wizard(t, prim_dir) && !t.id.empty()) {
                try {append_task_to_yaml(tasks_yaml, generate_task_yaml(t));}
                catch(const std::exception& error) {
                    std::printf(r2r::cli::tr("\r\n保存任务失败: %s\r\n按任意键返回"),error.what());
                    read_key();
                }
            }
        }
    }
}

// Independent versioned resources are shared by every primitive in a project.
void edit_project_resources(const std::string& project_root) {
    const auto root=std::filesystem::path(project_root)/"resources";
    int selected=0;
    for(;;) {
        std::vector<std::filesystem::path> descriptors;
        std::error_code ec;
        std::vector<std::filesystem::path> resource_roots{root};
        for(const auto& package:resource_packages(project_root))
            resource_roots.push_back(std::filesystem::path(package)/"assets/resources");
        for(const auto& resource_root:resource_roots) {
            if(!std::filesystem::is_directory(resource_root,ec)) continue;
            for(const auto& name:std::filesystem::directory_iterator(resource_root,ec)) {
                if(!name.is_directory(ec)||name.is_symlink(ec)) continue;
                for(const auto& version:std::filesystem::directory_iterator(name.path(),ec))
                    if(!version.is_symlink(ec)&&std::filesystem::is_regular_file(version.path()/"resource.json",ec))
                        descriptors.push_back(version.path()/"resource.json");
            }
        }
        std::sort(descriptors.begin(),descriptors.end());
        selected=std::min(selected,(int)descriptors.size());
        header(r2r::cli::tr("资源包（独立共享 / 嵌入原语）"));
        for(int i=0;i<(int)descriptors.size();++i)
            draw_row(selected==i,descriptors[i].parent_path().parent_path().filename().string()+"@"+
                descriptors[i].parent_path().filename().string(),descriptors[i].string());
        draw_row(selected==(int)descriptors.size(),r2r::cli::tr("＋ 新建资源包（向导）"),"");
        footer(r2r::cli::tr("↑↓ 选择   Enter 查看/新建   q 返回"));
        int key=read_key();
        if(key=='q'||key==KEY_ESC||key==KEY_EOF) return;
        if(key==KEY_UP&&selected>0) --selected;
        if(key==KEY_DOWN&&selected<(int)descriptors.size()) ++selected;
        if(key!=KEY_ENTER) continue;
        if(selected==(int)descriptors.size()) {
            ResourceDraft draft;draft.root=root.string();
            run_resource_wizard(draft,project_root);
        } else {
            header(r2r::cli::tr("共享资源引用"));
            std::printf(r2r::cli::tr("  资源描述：%s\r\n"),descriptors[selected].c_str());
            std::printf(r2r::cli::tr("  Python/C++：ResourceSpec.from_file / ResourceSpec::from_file 读取。\r\n"));
            std::printf(r2r::cli::tr("  独立共享：多个原语使用各自的 ResourceManager.acquire(spec) 读取同一资源包。\r\n"));
            std::printf(r2r::cli::tr("  嵌入资源的 package:// 相对所属原语包；跨原语复用请创建独立资源包。\r\n"));
            std::printf(r2r::cli::tr("  原语的包目录和当前工作目录可以不同；加载实例各自管理。\r\n"));
            footer(r2r::cli::tr("按任意键返回"));read_key();
        }
    }
}

// Named Environment Submenu: Read only list (Construction of Environment r2r env create, related to /wheels not suitable for inlinking).
void edit_project_envs(r2r::project::ProjectManifest& p, const std::string& venvs_dir) {
    std::error_code ec;
    int sel = 0;
    for (;;) {
        header(r2r::cli::tr("命名环境"));
        // + combinations of venvs/ directories recorded with project.yaml
        std::vector<std::string> names;
        for (const auto& e : p.environments) names.push_back(e.name + "  (py" + e.python + ")");
        if (fs::exists(venvs_dir, ec))
            for (const auto& de : fs::directory_iterator(venvs_dir, ec))
                if (de.is_directory()) { /* Directory exists but is not registered, hint */ }
        for (int i = 0; i < (int)names.size(); ++i) draw_row(sel == i, names[i], "");
        draw_row(sel == (int)names.size(), r2r::cli::tr("＋ 登记环境（名/py 版本）"), "");
        footer(r2r::cli::tr("↑↓ 移动   Enter 登记   d 删除   Esc/q 返回   （建 venv：r2r env create）"));
        int k = read_key();
        if (k == KEY_ESC || k == 'q' || k == KEY_EOF) return;
        if (k == KEY_UP) { if (sel > 0) sel--; }
        else if (k == KEY_DOWN) { if (sel < (int)p.environments.size()) sel++; }
        else if (k == 'd') { if (sel < (int)p.environments.size()) {
            p.environments.erase(p.environments.begin() + sel); if (sel > 0) sel--; } }
        else if (k == KEY_ENTER && sel == (int)p.environments.size()) {
            r2r::project::EnvRef er;
            if (edit_line(r2r::cli::tr("环境名（对应 venvs/<名>/）"), er.name) && !er.name.empty()) {
                er.python = "3.11";
                if (edit_line(r2r::cli::tr("Python 版本（如 3.11）"), er.python))
                    p.environments.push_back(er);
            }
        }
    }
}

// The Project Wizard's Main Cycle (creates the same / editor).
bool run_project_wizard_impl(r2r::project::ProjectManifest& p, const std::string& proj_root) {
    RawMode raw;
    if (!raw.ok) { std::cerr << r2r::cli::tr("无法进入终端原始模式。\n"); return false; }
    std::string prim_dir = (fs::path(proj_root) / p.primitives_rel).string();
    const auto config=fs::path(proj_root)/p.config_rel;
    if(fs::exists(config)) {
        const auto node=YAML::LoadFile(config.string());
        if(node["extensions"] && node["extensions"]["python_primitive_dir"])
            prim_dir=fs::weakly_canonical(config.parent_path()/node["extensions"]["python_primitive_dir"].as<std::string>()).string();
    }
    const fs::path tasks_yaml = fs::path(proj_root) / p.tasks_rel;
    const std::string venvs_dir = (fs::path(proj_root) / "venvs").string();

    int sel = 0;
    for (;;) {
        header(r2r::cli::tr("R2R 工程配置 · ") + (p.name.empty() ? r2r::cli::tr("(未命名)") : p.name));
        std::vector<std::pair<std::string, std::string>> rows;
        rows.push_back({r2r::cli::tr("工程名"), p.name.empty() ? r2r::cli::tr("(建议填写)") : p.name});
        rows.push_back({r2r::cli::tr("节点 UUID"), p.node_uuid.empty() ? r2r::cli::tr("(默认 <名>_node)") : p.node_uuid});
        rows.push_back({r2r::cli::tr("形态 morphology"), p.morphology});
        {
            std::string gjoin;
            for (size_t i = 0; i < p.groups.size(); ++i) { if (i) gjoin += ","; gjoin += p.groups[i]; }
            rows.push_back({r2r::cli::tr("分组 groups"), gjoin.empty() ? r2r::cli::tr("(无)") : gjoin});
        }
        {
            // Description of robots: Name of + manufacturer / products
            std::string rb = p.robot_name.empty() ? r2r::cli::tr("(未命名)") : p.robot_name;
            if (!p.robot_vendor.empty())
                rb += "  " + p.robot_vendor + (p.robot_product.empty() ? "" : "/" + p.robot_product);
            rows.push_back({r2r::cli::tr("机器人 robot"), rb + " ›"});
        }
        {
            // Cluster security summary: role + encrypted / check switch + (CA time) rotation cycle.
            std::string sec = p.sec_role;
            if (p.sec_encrypt) sec += r2r::cli::tr(" +加密");
            if (p.sec_require_auth) sec += r2r::cli::tr(" +校验");
            if (p.sec_role == "ca" && p.sec_rotation_enabled)
                sec += r2r::cli::tr(" +轮换") + std::to_string(p.sec_rotation_interval_s) + "s";
            rows.push_back({r2r::cli::tr("集群安全"), sec + " ›"});
        }
        rows.push_back({r2r::cli::tr("网络"), "ip " + p.interface_ip + " / " + p.zenoh_mode +
                                (p.zenoh_listen.empty() ? "" : " / listen " + std::to_string(p.zenoh_listen.size())) +
                                " / zenoh " + std::to_string(p.zenoh_port) + " ›"});
        rows.push_back({r2r::cli::tr("能力与原语"), "(" + std::to_string(count_primitives(prim_dir)) + ") ›"});
        rows.push_back({r2r::cli::tr("任务"), "(" + std::to_string(count_tasks(tasks_yaml)) + ") ›"});
        rows.push_back({r2r::cli::tr("命名环境"), "(" + std::to_string(p.environments.size()) + ") ›"});
        rows.push_back({r2r::cli::tr("资源包"), r2r::cli::tr("独立共享 / 嵌入原语 ›")});
        for (int i = 0; i < (int)rows.size(); ++i)
            draw_row(sel == i, rows[i].first, rows[i].second);

        std::printf(r2r::cli::tr("\r\n  工程目录：%s\r\n"), proj_root.c_str());
        footer(r2r::cli::tr("↑↓ 移动   Enter 编辑   s 保存   q 取消"));
        int k = read_key();
        if (k == 'q' || k == KEY_ESC || k == KEY_EOF) {
            int r = choose_cycle(r2r::cli::tr("放弃改动并退出？"), {r2r::cli::tr("否，继续编辑"), r2r::cli::tr("是，退出")}, 0);
            if (r == 1) return false;
            continue;
        }
        if (k == KEY_UP) { if (sel > 0) sel--; continue; }
        if (k == KEY_DOWN) { if (sel < (int)rows.size() - 1) sel++; continue; }
        if (k == 's') {
            if (r2r::project::validate_network(p).empty()) return true;
            int r = choose_cycle(r2r::cli::tr("网络配置有误（见「网络」子菜单），仍要保存？"), {r2r::cli::tr("否，回去改"), r2r::cli::tr("是，保存")}, 0);
            if (r == 1) return true;
            continue;
        }
        if (k != KEY_ENTER) continue;

        switch (sel) {
            case 0: edit_line(r2r::cli::tr("工程名"), p.name); break;
            case 1: edit_line(r2r::cli::tr("节点 UUID（留空=默认）"), p.node_uuid); break;
            case 2: {
                std::vector<std::string> opts = {"Humanoid", "Quadruped", "Wheeled", "Arm", "Generic"};
                int cur = 0;
                for (int i = 0; i < (int)opts.size(); ++i) if (opts[i] == p.morphology) cur = i;
                int r = choose_cycle(r2r::cli::tr("形态 morphology"), opts, cur);
                if (r >= 0) p.morphology = opts[r];
                break;
            }
            case 3: {
                // Group: Comma-separated single-line editing, split into multi-value storage back to p.groups.
                std::string gjoin;
                for (size_t i = 0; i < p.groups.size(); ++i) { if (i) gjoin += ","; gjoin += p.groups[i]; }
                edit_line(r2r::cli::tr("分组 groups（逗号分隔，可空）"), gjoin);
                p.groups.clear();
                size_t start = 0;
                while (start <= gjoin.size()) {
                    size_t comma = gjoin.find(',', start);
                    std::string seg = gjoin.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
                    size_t b = seg.find_first_not_of(" \t");
                    size_t e = seg.find_last_not_of(" \t");
                    if (b != std::string::npos) p.groups.push_back(seg.substr(b, e - b + 1));
                    if (comma == std::string::npos) break;
                    start = comma + 1;
                }
                break;
            }
            case 4: {
                // The robot description submenu: name (only in the cluster, requirements.name orientation failed when renamed)
                // + Model Two (producer / products, matching the primitive spec.compatible).
                int rs = 0;
                for (;;) {
                    header(r2r::cli::tr("机器人描述"));
                    draw_row(rs == 0, r2r::cli::tr("名称 name"), p.robot_name.empty() ? r2r::cli::tr("(未命名)") : p.robot_name);
                    draw_row(rs == 1, r2r::cli::tr("厂商 vendor"), p.robot_vendor.empty() ? r2r::cli::tr("(未声明)") : p.robot_vendor);
                    draw_row(rs == 2, r2r::cli::tr("产品 product"), p.robot_product.empty() ? r2r::cli::tr("(未声明)") : p.robot_product);
                    std::printf(r2r::cli::tr("\r\n  名称在集群内应唯一；未声明厂商的节点不接声明了 compatible 的原语。\r\n"));
                    footer(r2r::cli::tr("↑↓ 移动   Enter 编辑   q 返回"));
                    int rk = read_key();
                    if (rk == 'q' || rk == KEY_ESC || rk == KEY_EOF) break;
                    if (rk == KEY_UP) { if (rs > 0) rs--; continue; }
                    if (rk == KEY_DOWN) { if (rs < 2) rs++; continue; }
                    if (rk != KEY_ENTER) continue;
                    if (rs == 0) edit_line(r2r::cli::tr("机器人名称（可空）"), p.robot_name);
                    else if (rs == 1) edit_line(r2r::cli::tr("厂商 vendor（可空）"), p.robot_vendor);
                    else edit_line(r2r::cli::tr("产品 product（可空）"), p.robot_product);
                }
                break;
            }
            case 5: {
                // Submenu for cluster security: Role / require_auth / encrypt / (CA) rotation switch + cycle.
                for (;;) {
                    header(r2r::cli::tr("集群安全"));
                    // secret mask shows: ex-4 post-4 + ...; empty display of ( placeholder ); short-value cover.
                    auto mask_secret = [](const std::string& s) -> std::string {
                        if (s.empty()) return r2r::cli::tr("(占位符 CHANGE_ME)");
                        if (s.size() <= 8) return std::string(s.size(), '*');
                        return s.substr(0, 4) + "…" + s.substr(s.size() - 4);
                    };
                    // Random 64hex generation (same RAND_bytes mode as cli_secret/cli_project).
                    auto gen_secret = []() -> std::string {
                        unsigned char buf[32];
                        if (RAND_bytes(buf, sizeof(buf)) != 1) return "";
                        std::ostringstream ss; ss << std::hex << std::setfill('0');
                        for (unsigned char c : buf) ss << std::setw(2) << (int)c;
                        return ss.str();
                    };
                    // Dynamic rows: secret always exists; two rows rotate only role=ca. The index is indexed by a number of names.
                    std::vector<std::pair<std::string, std::string>> sr;
                    sr.push_back({r2r::cli::tr("角色 role"), p.sec_role});
                    sr.push_back({r2r::cli::tr("RPC 身份校验 require_auth"), p.sec_require_auth ? "[X]" : "[ ]"});
                    sr.push_back({r2r::cli::tr("载荷加密 encrypt"), p.sec_encrypt ? "[X]" : "[ ]"});
                    sr.push_back({r2r::cli::tr("集群密钥 cluster_secret"), mask_secret(p.sec_cluster_secret)});
                    const int IDX_ROLE = 0, IDX_AUTH = 1, IDX_ENC = 2, IDX_SECRET = 3;
                    int IDX_ROT = -1, IDX_ROT_IV = -1;
                    if (p.sec_role == "ca") {
                        IDX_ROT = (int)sr.size();
                        sr.push_back({r2r::cli::tr("自动轮换 key_rotation"), p.sec_rotation_enabled ? "[X]" : "[ ]"});
                        IDX_ROT_IV = (int)sr.size();
                        sr.push_back({r2r::cli::tr("轮换周期(秒)"), std::to_string(p.sec_rotation_interval_s)});
                    }
                    static int ssel = 0;
                    if (ssel >= (int)sr.size()) ssel = (int)sr.size() - 1;
                    for (int i = 0; i < (int)sr.size(); ++i) draw_row(ssel == i, sr[i].first, sr[i].second);
                    footer(r2r::cli::tr("↑↓ 移动   Enter 改   b/q 返回"));
                    int sk = read_key();
                    if (sk == 'b' || sk == 'q' || sk == KEY_ESC) break;
                    if (sk == KEY_UP) { if (ssel > 0) ssel--; continue; }
                    if (sk == KEY_DOWN) { if (ssel < (int)sr.size() - 1) ssel++; continue; }
                    if (sk != KEY_ENTER) continue;
                    if (ssel == IDX_ROLE) {
                        std::vector<std::string> opts = {"node", "ca"};
                        int cur = (p.sec_role == "ca") ? 1 : 0;
                        int r = choose_cycle(r2r::cli::tr("角色 role"), opts, cur);
                        if (r >= 0) p.sec_role = opts[r];
                    } else if (ssel == IDX_AUTH) {
                        p.sec_require_auth = !p.sec_require_auth;
                    } else if (ssel == IDX_ENC) {
                        p.sec_encrypt = !p.sec_encrypt;
                    } else if (ssel == IDX_SECRET) {
                        // Subaction: Enter / manually and randomly to generate / to view the specification.
                        int op = choose_cycle(r2r::cli::tr("集群密钥 cluster_secret"), {r2r::cli::tr("手动输入"), r2r::cli::tr("随机生成"), r2r::cli::tr("查看明文")}, 0);
                        if (op == 0) {
                            std::string s = p.sec_cluster_secret;
                            if (edit_line(r2r::cli::tr("集群密钥（留空=占位符；全集群须一致）"), s)) p.sec_cluster_secret = s;
                        } else if (op == 1) {
                            std::string s = gen_secret();
                            if (!s.empty()) p.sec_cluster_secret = s;
                        } else if (op == 2) {
                            header(r2r::cli::tr("cluster_secret 明文"));
                            std::printf("\r\n  %s\r\n\r\n",
                                        p.sec_cluster_secret.empty() ? r2r::cli::tr("(未设置，用占位符)") : p.sec_cluster_secret.c_str());
                            footer(r2r::cli::tr("任意键返回"));
                            read_key();
                        }
                    } else if (ssel == IDX_ROT) {
                        p.sec_rotation_enabled = !p.sec_rotation_enabled;
                    } else if (ssel == IDX_ROT_IV) {
                        std::string s = std::to_string(p.sec_rotation_interval_s);
                        edit_line(r2r::cli::tr("轮换周期(秒，最小 60)"), s);
                        int v = std::atoi(s.c_str());
                        p.sec_rotation_interval_s = v < 60 ? 60 : v;
                    }
                }
                break;
            }
            case 6: edit_project_network(p); break;
            case 7: edit_project_primitives(prim_dir); break;
            case 8: edit_project_tasks(tasks_yaml, prim_dir); break;
            case 9: edit_project_envs(p, venvs_dir); break;
            case 10: edit_project_resources(proj_root); break;
        }
    }
}

}  // namespace

}  // namespace r2r::scaffold

// External cover: forward to r2r::scaffold to access TUI helper 's realization.
namespace r2r::project {
bool run_project_wizard(ProjectManifest& p, const std::string& proj_root) {
    return r2r::scaffold::run_project_wizard_impl(p, proj_root);
}
}  // namespace r2r::project
