// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#ifdef _WIN32

#include <termbox2.h>

#include "terminal.h"

#include <windows.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

namespace {

bool initialized = false;
HANDLE console_input = INVALID_HANDLE_VALUE;
HANDLE console_output = INVALID_HANDLE_VALUE;
DWORD original_input_mode = 0;
DWORD original_output_mode = 0;
UINT original_input_cp = 0;
UINT original_output_cp = 0;
int screen_width = -1;
int screen_height = -1;
std::vector<tb_cell> back_buffer;
std::vector<tb_cell> front_buffer;
uintattr_t clear_foreground = TB_DEFAULT;
uintattr_t clear_background = TB_DEFAULT;
int input_mode = TB_INPUT_ESC;
int output_mode = TB_OUTPUT_NORMAL;
int cursor_x = -1;
int cursor_y = -1;
bool cursor_visible = true;
int last_error = 0;
std::deque<tb_event> pending_events;
ULONGLONG paste_burst_until = 0;

tb_cell clearCell() { return {.ch = ' ', .fg = clear_foreground, .bg = clear_background}; }

void fillBuffer(std::vector<tb_cell>& buffer, const tb_cell cell) { std::fill(buffer.begin(), buffer.end(), cell); }

bool consoleSize(int& width, int& height) {
    CONSOLE_SCREEN_BUFFER_INFO information{};
    if (!GetConsoleScreenBufferInfo(console_output, &information)) return false;
    width = information.srWindow.Right - information.srWindow.Left + 1;
    height = information.srWindow.Bottom - information.srWindow.Top + 1;
    return width > 0 && height > 0;
}

void resizeBuffers(const int width, const int height) {
    screen_width = std::max(1, width);
    screen_height = std::max(1, height);
    back_buffer.assign(static_cast<std::size_t>(screen_width * screen_height), clearCell());
    front_buffer.assign(back_buffer.size(), {.ch = 0xffffffff, .fg = 0xffff, .bg = 0xffff});
}

bool writeOutput(const char* bytes, const std::size_t size) {
    std::size_t written_total = 0;
    while (written_total < size) {
        DWORD written = 0;
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(size - written_total, 1u << 20));
        if (!WriteFile(console_output, bytes + written_total, chunk, &written, nullptr)) {
            last_error = static_cast<int>(GetLastError());
            return false;
        }
        written_total += written;
    }
    return true;
}

bool writeOutput(const std::string& bytes) { return writeOutput(bytes.data(), bytes.size()); }

void appendf(std::string& output, const char* format, ...) {
    std::va_list arguments;
    va_start(arguments, format);
    char buffer[128];
    const int length = std::vsnprintf(buffer, sizeof(buffer), format, arguments);
    va_end(arguments);
    if (length > 0) output.append(buffer, static_cast<std::size_t>(std::min<int>(length, sizeof(buffer) - 1)));
}

void appendColor(std::string& output, const uintattr_t attributes, const bool foreground) {
    if ((attributes & 0x00ff) == 0 && (attributes & TB_HI_BLACK) == 0) return;
    if (output_mode == TB_OUTPUT_256) {
        int color = attributes & 0x00ff;
        if ((attributes & TB_HI_BLACK) != 0) color = 1;
        appendf(output, "\x1b[%d;5;%dm", foreground ? 38 : 48, std::max(0, color - 1));
        return;
    }
    const int color = (attributes & 0x000f) - 1;
    if (color >= 0 && color < 8) appendf(output, "\x1b[%dm", (foreground ? 30 : 40) + color);
}

void appendStyle(std::string& output, const uintattr_t foreground, const uintattr_t background) {
    output += "\x1b[0m";
    if ((foreground & TB_BOLD) != 0) output += "\x1b[1m";
    if ((foreground & TB_DIM) != 0) output += "\x1b[2m";
    if ((foreground & TB_ITALIC) != 0) output += "\x1b[3m";
    if ((foreground & TB_UNDERLINE) != 0) output += "\x1b[4m";
    if ((foreground & TB_BLINK) != 0) output += "\x1b[5m";
    if ((foreground & TB_REVERSE) != 0 || (background & TB_REVERSE) != 0) output += "\x1b[7m";
    appendColor(output, foreground, true);
    appendColor(output, background, false);
}

std::size_t cellIndex(const int x, const int y) { return static_cast<std::size_t>(y * screen_width + x); }

bool inBounds(const int x, const int y) { return x >= 0 && x < screen_width && y >= 0 && y < screen_height; }

int keyForVirtualKey(const WORD key) {
    switch (key) {
        case VK_F1: return TB_KEY_F1;
        case VK_F2: return TB_KEY_F2;
        case VK_F3: return TB_KEY_F3;
        case VK_F4: return TB_KEY_F4;
        case VK_F5: return TB_KEY_F5;
        case VK_F6: return TB_KEY_F6;
        case VK_F7: return TB_KEY_F7;
        case VK_F8: return TB_KEY_F8;
        case VK_F9: return TB_KEY_F9;
        case VK_F10: return TB_KEY_F10;
        case VK_F11: return TB_KEY_F11;
        case VK_F12: return TB_KEY_F12;
        case VK_INSERT: return TB_KEY_INSERT;
        case VK_DELETE: return TB_KEY_DELETE;
        case VK_HOME: return TB_KEY_HOME;
        case VK_END: return TB_KEY_END;
        case VK_PRIOR: return TB_KEY_PGUP;
        case VK_NEXT: return TB_KEY_PGDN;
        case VK_UP: return TB_KEY_ARROW_UP;
        case VK_DOWN: return TB_KEY_ARROW_DOWN;
        case VK_LEFT: return TB_KEY_ARROW_LEFT;
        case VK_RIGHT: return TB_KEY_ARROW_RIGHT;
        case VK_BACK: return TB_KEY_BACKSPACE;
        case VK_TAB: return TB_KEY_TAB;
        case VK_RETURN: return TB_KEY_ENTER;
        case VK_ESCAPE: return TB_KEY_ESC;
        default: return 0;
    }
}

uint8_t modifiersFor(const DWORD state) {
    uint8_t modifiers = 0;
    if ((state & (LEFT_ALT_PRESSED | RIGHT_ALT_PRESSED)) != 0) modifiers |= TB_MOD_ALT;
    if ((state & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) != 0) modifiers |= TB_MOD_CTRL;
    if ((state & SHIFT_PRESSED) != 0) modifiers |= TB_MOD_SHIFT;
    return modifiers;
}

bool convertInputRecord(const INPUT_RECORD& record, tb_event& event) {
    event = {};
    if (record.EventType == KEY_EVENT) {
        const KEY_EVENT_RECORD& key = record.Event.KeyEvent;
        if (!key.bKeyDown) return false;
        event.type = TB_EVENT_KEY;
        event.mod = modifiersFor(key.dwControlKeyState);
        event.key = static_cast<uint16_t>(keyForVirtualKey(key.wVirtualKeyCode));
        const wchar_t character = key.uChar.UnicodeChar;
        if (event.key == 0) {
            if (character >= 1 && character <= 26 && (event.mod & TB_MOD_CTRL) != 0) {
                event.key = static_cast<uint16_t>(character);
            } else if (character != 0) {
                event.ch = character;
            } else if ((event.mod & TB_MOD_CTRL) != 0 && key.wVirtualKeyCode >= 'A' && key.wVirtualKeyCode <= 'Z') {
                event.key = static_cast<uint16_t>(key.wVirtualKeyCode - 'A' + 1);
                event.ch = 0;
            }
        }
        if (event.key == 0 && event.ch == 0) return false;
        return true;
    }
    if (record.EventType == WINDOW_BUFFER_SIZE_EVENT) {
        // The event carries the backing buffer dimensions. Windows Terminal's
        // visible viewport can be smaller, so query the window rectangle for
        // the size the UI should actually lay out against.
        int width = 0;
        int height = 0;
        if (!consoleSize(width, height)) {
            const COORD size = record.Event.WindowBufferSizeEvent.dwSize;
            width = size.X;
            height = size.Y;
        }
        resizeBuffers(width, height);
        event.type = TB_EVENT_RESIZE;
        event.w = screen_width;
        event.h = screen_height;
        return true;
    }
    if (record.EventType == MOUSE_EVENT && (input_mode & TB_INPUT_MOUSE) != 0) {
        const MOUSE_EVENT_RECORD& mouse = record.Event.MouseEvent;
        event.type = TB_EVENT_MOUSE;
        event.x = mouse.dwMousePosition.X;
        event.y = mouse.dwMousePosition.Y;
        event.mod = modifiersFor(mouse.dwControlKeyState);
        if ((mouse.dwEventFlags & MOUSE_WHEELED) != 0) {
            event.key = static_cast<SHORT>(HIWORD(mouse.dwButtonState)) > 0 ? TB_KEY_MOUSE_WHEEL_UP
                                                                            : TB_KEY_MOUSE_WHEEL_DOWN;
        } else if ((mouse.dwEventFlags & MOUSE_MOVED) != 0) {
            event.mod |= TB_MOD_MOTION;
        } else if ((mouse.dwButtonState & FROM_LEFT_1ST_BUTTON_PRESSED) != 0) {
            event.key = TB_KEY_MOUSE_LEFT;
        } else if ((mouse.dwButtonState & RIGHTMOST_BUTTON_PRESSED) != 0) {
            event.key = TB_KEY_MOUSE_RIGHT;
        } else if ((mouse.dwButtonState & FROM_LEFT_2ND_BUTTON_PRESSED) != 0) {
            event.key = TB_KEY_MOUSE_MIDDLE;
        } else {
            event.key = TB_KEY_MOUSE_RELEASE;
        }
        return true;
    }
    return false;
}

}  // namespace

extern "C" {

int tb_init(void) {
    if (initialized) return TB_ERR_INIT_ALREADY;
    console_input = GetStdHandle(STD_INPUT_HANDLE);
    console_output = GetStdHandle(STD_OUTPUT_HANDLE);
    if (console_input == INVALID_HANDLE_VALUE || console_output == INVALID_HANDLE_VALUE ||
        !GetConsoleMode(console_input, &original_input_mode) || !GetConsoleMode(console_output, &original_output_mode)) {
        last_error = static_cast<int>(GetLastError());
        return TB_ERR_INIT_OPEN;
    }

    original_input_cp = GetConsoleCP();
    original_output_cp = GetConsoleOutputCP();
    SetConsoleCP(CP_UTF8);
    SetConsoleOutputCP(CP_UTF8);
    DWORD input_flags = ENABLE_WINDOW_INPUT | ENABLE_MOUSE_INPUT | ENABLE_EXTENDED_FLAGS;
    if ((input_mode & TB_INPUT_MOUSE) == 0) input_flags &= ~static_cast<DWORD>(ENABLE_MOUSE_INPUT);
    if (!SetConsoleMode(console_input, input_flags) ||
        !SetConsoleMode(console_output, original_output_mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING)) {
        last_error = static_cast<int>(GetLastError());
        SetConsoleMode(console_input, original_input_mode);
        return TB_ERR_INIT_OPEN;
    }

    int width = 0;
    int height = 0;
    if (!consoleSize(width, height)) {
        SetConsoleMode(console_input, original_input_mode);
        SetConsoleMode(console_output, original_output_mode);
        return TB_ERR_RESIZE_IOCTL;
    }
    resizeBuffers(width, height);
    initialized = true;
    writeOutput("\x1b[?1049h\x1b[2J\x1b[?25l", 20);
    return TB_OK;
}

int tb_init_file(const char*) { return tb_init(); }
int tb_init_fd(int) { return tb_init(); }
int tb_init_rwfd(int, int) { return tb_init(); }

int tb_shutdown(void) {
    if (!initialized) return TB_ERR_NOT_INIT;
    writeOutput("\x1b[0m\x1b[?25h\x1b[?1049l", 20);
    SetConsoleMode(console_input, original_input_mode);
    SetConsoleMode(console_output, original_output_mode);
    if (original_input_cp != 0) SetConsoleCP(original_input_cp);
    if (original_output_cp != 0) SetConsoleOutputCP(original_output_cp);
    initialized = false;
    back_buffer.clear();
    front_buffer.clear();
    screen_width = screen_height = -1;
    return TB_OK;
}

int tb_width(void) { return screen_width; }
int tb_height(void) { return screen_height; }

int tb_clear(void) {
    if (!initialized) return TB_ERR_NOT_INIT;
    fillBuffer(back_buffer, clearCell());
    return TB_OK;
}

int tb_set_clear_attrs(const uintattr_t fg, const uintattr_t bg) {
    clear_foreground = fg;
    clear_background = bg;
    return TB_OK;
}

int tb_present(void) {
    if (!initialized) return TB_ERR_NOT_INIT;
    std::string output;
    output.reserve(back_buffer.size() * 2);
    uintattr_t current_fg = 0xffff;
    uintattr_t current_bg = 0xffff;
    int expected_x = -2;
    int expected_y = -2;

    for (int y = 0; y < screen_height; ++y) {
        for (int x = 0; x < screen_width; ++x) {
            const std::size_t index = cellIndex(x, y);
            const tb_cell& back = back_buffer[index];
            if (front_buffer[index].ch == back.ch && front_buffer[index].fg == back.fg &&
                front_buffer[index].bg == back.bg) {
                continue;
            }
            if (x != expected_x || y != expected_y) appendf(output, "\x1b[%d;%dH", y + 1, x + 1);
            if (back.fg != current_fg || back.bg != current_bg) {
                appendStyle(output, back.fg, back.bg);
                current_fg = back.fg;
                current_bg = back.bg;
            }
            if (back.ch != 0) {
                char utf8[7];
                const int length = tb_utf8_unicode_to_char(utf8, tb_iswprint(back.ch) ? back.ch : 0xfffd);
                output.append(utf8, static_cast<std::size_t>(length));
            }
            expected_x = x + std::max(1, tb_wcwidth(back.ch));
            expected_y = y;
            front_buffer[index] = back;
        }
    }
    output += "\x1b[0m";
    if (cursor_visible && cursor_x >= 0 && cursor_y >= 0) {
        appendf(output, "\x1b[%d;%dH\x1b[?25h", cursor_y + 1, cursor_x + 1);
    } else {
        output += "\x1b[?25l";
    }
    return writeOutput(output) ? TB_OK : TB_ERR;
}

int tb_invalidate(void) {
    if (!initialized) return TB_ERR_NOT_INIT;
    fillBuffer(front_buffer, {.ch = 0xffffffff, .fg = 0xffff, .bg = 0xffff});
    return TB_OK;
}

int tb_set_cursor(const int x, const int y) {
    cursor_x = x;
    cursor_y = y;
    cursor_visible = true;
    return TB_OK;
}

int tb_hide_cursor(void) {
    cursor_visible = false;
    return TB_OK;
}

int tb_set_cell(const int x, const int y, const uint32_t ch, const uintattr_t fg, const uintattr_t bg) {
    if (!initialized) return TB_ERR_NOT_INIT;
    if (!inBounds(x, y)) return TB_ERR_OUT_OF_BOUNDS;
    back_buffer[cellIndex(x, y)] = {.ch = ch, .fg = fg, .bg = bg};
    const int width = tb_wcwidth(ch);
    if (width >= 2) {
        for (int extra = 1; extra < width && x + extra < screen_width; ++extra) {
            back_buffer[cellIndex(x + extra, y)] = {.ch = 0, .fg = fg, .bg = bg};
        }
    }
    return TB_OK;
}

int tb_get_cell(const int x, const int y, const int back, tb_cell** cell) {
    if (!initialized || !inBounds(x, y)) {
        *cell = nullptr;
        return TB_ERR_OUT_OF_BOUNDS;
    }
    *cell = &(back != 0 ? back_buffer : front_buffer)[cellIndex(x, y)];
    return TB_OK;
}

int tb_set_input_mode(const int mode) {
    if (mode == TB_INPUT_CURRENT) return input_mode;
    input_mode = mode;
    if (initialized) {
        DWORD flags = ENABLE_WINDOW_INPUT | ENABLE_EXTENDED_FLAGS;
        if ((mode & TB_INPUT_MOUSE) != 0) flags |= ENABLE_MOUSE_INPUT;
        SetConsoleMode(console_input, flags);
    }
    return input_mode;
}

int tb_set_output_mode(const int mode) {
    if (mode == TB_OUTPUT_CURRENT) return output_mode;
    output_mode = mode;
    return TB_OK;
}

int tb_peek_event(tb_event* event, const int timeout_ms) {
    if (!initialized) return TB_ERR_NOT_INIT;
    if (!pending_events.empty()) {
        *event = pending_events.front();
        pending_events.pop_front();
        return TB_OK;
    }
    int visible_width = 0;
    int visible_height = 0;
    if (consoleSize(visible_width, visible_height) &&
        (visible_width != screen_width || visible_height != screen_height)) {
        resizeBuffers(visible_width, visible_height);
        *event = {.type = TB_EVENT_RESIZE,
                  .w = static_cast<uint16_t>(screen_width),
                  .h = static_cast<uint16_t>(screen_height)};
        return TB_OK;
    }
    const ULONGLONG start = GetTickCount64();
    while (true) {
        const ULONGLONG elapsed = GetTickCount64() - start;
        const DWORD remaining = timeout_ms < 0 || elapsed >= static_cast<ULONGLONG>(timeout_ms)
                                    ? 0
                                    : static_cast<DWORD>(timeout_ms - static_cast<int>(elapsed));
        const DWORD waited = WaitForSingleObject(console_input, remaining);
        if (waited == WAIT_TIMEOUT) return TB_ERR_NO_EVENT;
        if (waited != WAIT_OBJECT_0) {
            last_error = static_cast<int>(GetLastError());
            return TB_ERR_POLL;
        }
        INPUT_RECORD records[16];
        DWORD count = 0;
        if (!ReadConsoleInputW(console_input, records, static_cast<DWORD>(std::size(records)), &count)) {
            last_error = static_cast<int>(GetLastError());
            return TB_ERR_READ;
        }
        std::vector<tb_event> converted_events;
        int key_count = 0;
        int printable_count = 0;
        int enter_count = 0;
        for (DWORD index = 0; index < count; ++index) {
            tb_event converted{};
            if (!convertInputRecord(records[index], converted)) continue;
            converted_events.push_back(converted);
            if (converted.type == TB_EVENT_KEY) {
                ++key_count;
                if (converted.ch != 0) ++printable_count;
                if (converted.key == TB_KEY_ENTER) ++enter_count;
            }
        }

        // Windows Console has no paste events in ReadConsoleInput unless the
        // application abandons input records for VT input. Pasted text does,
        // however, arrive as a dense batch. Treat batches with several fast
        // printable keys, or text around Enter, as paste so a multiline paste
        // cannot submit at its first newline. A short continuation window
        // covers a final Enter split into the next console-input batch.
        const ULONGLONG now = GetTickCount64();
        // Do not capture an Enter-only batch here: it may be the user
        // submitting immediately after paste. Printable continuation batches
        // are unambiguous chunks of a larger paste.
        const bool continues_paste = printable_count != 0 && enter_count == 0 && now <= paste_burst_until;
        const bool paste_batch = key_count != 0 &&
                                 ((enter_count != 0 && key_count > 1) || printable_count >= 6 || continues_paste);
        if (paste_batch) {
            pending_events.push_back({.type = microcodex::terminal::paste_start_event});
            for (const tb_event& converted : converted_events) pending_events.push_back(converted);
            pending_events.push_back({.type = microcodex::terminal::paste_end_event});
            paste_burst_until = now + 150;
        } else {
            for (const tb_event& converted : converted_events) pending_events.push_back(converted);
        }
        if (!pending_events.empty()) {
            *event = pending_events.front();
            pending_events.pop_front();
            return TB_OK;
        }
        if (timeout_ms >= 0 && GetTickCount64() - start >= static_cast<ULONGLONG>(timeout_ms)) return TB_ERR_NO_EVENT;
    }
}

int tb_poll_event(tb_event* event) { return tb_peek_event(event, -1); }
int tb_get_fds(int*, int*) { return TB_ERR; }

int tb_print_ex(const int x, const int y, const uintattr_t fg, const uintattr_t bg, size_t* out_width,
                const char* string) {
    if (!initialized) return TB_ERR_NOT_INIT;
    if (!inBounds(x, y)) return TB_ERR_OUT_OF_BOUNDS;
    int cursor = x;
    int row = y;
    std::size_t width = 0;
    const char* position = string;
    while (*position != '\0') {
        if (*position == '\n') {
            ++row;
            cursor = x;
            ++position;
            continue;
        }
        uint32_t codepoint = 0xfffd;
        const int length = tb_utf8_char_to_unicode(&codepoint, position);
        if (length <= 0) break;
        position += length;
        const int cell_width = std::max(1, tb_wcwidth(codepoint));
        if (inBounds(cursor, row)) tb_set_cell(cursor, row, codepoint, fg, bg);
        cursor += cell_width;
        width += static_cast<std::size_t>(cell_width);
    }
    if (out_width != nullptr) *out_width = width;
    return TB_OK;
}

int tb_print(const int x, const int y, const uintattr_t fg, const uintattr_t bg, const char* string) {
    return tb_print_ex(x, y, fg, bg, nullptr, string);
}

int tb_printf_ex(const int x, const int y, const uintattr_t fg, const uintattr_t bg, size_t* out_width,
                 const char* format, ...) {
    std::va_list arguments;
    va_start(arguments, format);
    char buffer[4096];
    const int length = std::vsnprintf(buffer, sizeof(buffer), format, arguments);
    va_end(arguments);
    if (length < 0) return TB_ERR;
    buffer[sizeof(buffer) - 1] = '\0';
    return tb_print_ex(x, y, fg, bg, out_width, buffer);
}

int tb_printf(const int x, const int y, const uintattr_t fg, const uintattr_t bg, const char* format, ...) {
    std::va_list arguments;
    va_start(arguments, format);
    char buffer[4096];
    const int length = std::vsnprintf(buffer, sizeof(buffer), format, arguments);
    va_end(arguments);
    if (length < 0) return TB_ERR;
    buffer[sizeof(buffer) - 1] = '\0';
    return tb_print(x, y, fg, bg, buffer);
}

int tb_send(const char* buffer, const std::size_t size) {
    if (!initialized) return TB_ERR_NOT_INIT;
    return writeOutput(buffer, size) ? TB_OK : TB_ERR;
}

int tb_sendf(const char* format, ...) {
    std::va_list arguments;
    va_start(arguments, format);
    char buffer[4096];
    const int length = std::vsnprintf(buffer, sizeof(buffer), format, arguments);
    va_end(arguments);
    if (length < 0) return TB_ERR;
    return tb_send(buffer, static_cast<std::size_t>(std::min<int>(length, sizeof(buffer) - 1)));
}

int tb_set_func(int, int (*)(tb_event*, size_t*)) { return TB_ERR; }

int tb_utf8_char_length(const char c) {
    const unsigned char byte = static_cast<unsigned char>(c);
    if (byte < 0x80) return 1;
    if (byte < 0xc2) return 1;
    if (byte < 0xe0) return 2;
    if (byte < 0xf0) return 3;
    if (byte < 0xf8) return 4;
    return 1;
}

int tb_utf8_char_to_unicode(uint32_t* out, const char* c) {
    if (*c == '\0') return 0;
    const int length = tb_utf8_char_length(*c);
    uint32_t result = static_cast<unsigned char>(c[0]) & (length == 1 ? 0x7f : length == 2 ? 0x1f : length == 3 ? 0x0f : 0x07);
    int index = 1;
    for (; index < length && c[index] != '\0'; ++index) {
        result = (result << 6) | (static_cast<unsigned char>(c[index]) & 0x3f);
    }
    if (index != length) return -index;
    *out = result;
    return length;
}

int tb_utf8_unicode_to_char(char* out, uint32_t c) {
    int length = 0;
    uint32_t first = 0;
    if (c < 0x80) {
        length = 1;
    } else if (c < 0x800) {
        first = 0xc0;
        length = 2;
    } else if (c < 0x10000) {
        first = 0xe0;
        length = 3;
    } else {
        first = 0xf0;
        length = 4;
    }
    for (int index = length - 1; index > 0; --index) {
        out[index] = static_cast<char>((c & 0x3f) | 0x80);
        c >>= 6;
    }
    out[0] = static_cast<char>(c | first);
    out[length] = '\0';
    return length;
}

int tb_last_errno(void) { return last_error; }

const char* tb_strerror(const int error) {
    switch (error) {
        case TB_OK: return "Success";
        case TB_ERR_NEED_MORE: return "Not enough input";
        case TB_ERR_INIT_ALREADY: return "Termbox initialized already";
        case TB_ERR_INIT_OPEN: return "Could not open the Windows console";
        case TB_ERR_MEM: return "Out of memory";
        case TB_ERR_NO_EVENT: return "No event";
        case TB_ERR_NOT_INIT: return "Termbox not initialized";
        case TB_ERR_OUT_OF_BOUNDS: return "Out of bounds";
        default: return "Windows console error";
    }
}

tb_cell* tb_cell_buffer(void) { return initialized ? back_buffer.data() : nullptr; }
int tb_has_truecolor(void) { return 0; }
int tb_has_egc(void) { return 0; }
int tb_attr_width(void) { return 16; }
const char* tb_version(void) { return "microcodex-windows"; }

int tb_iswprint(const uint32_t ch) { return tb_wcwidth(ch) >= 0 ? 1 : 0; }

int tb_wcwidth(const uint32_t ch) {
    if (ch == 0) return 0;
    if (ch < 32 || (ch >= 0x7f && ch < 0xa0) || ch > 0x10ffff) return -1;
    if ((ch >= 0x0300 && ch <= 0x036f) || (ch >= 0x0483 && ch <= 0x0489) || (ch >= 0x0591 && ch <= 0x05bd) ||
        (ch >= 0x0610 && ch <= 0x061a) || (ch >= 0x064b && ch <= 0x065f) || ch == 0x200b || ch == 0x200d ||
        (ch >= 0xfe00 && ch <= 0xfe0f) || (ch >= 0xe0100 && ch <= 0xe01ef)) {
        return 0;
    }
    if ((ch >= 0x1100 && ch <= 0x115f) || ch == 0x2329 || ch == 0x232a || (ch >= 0x2e80 && ch <= 0xa4cf) ||
        (ch >= 0xac00 && ch <= 0xd7a3) || (ch >= 0xf900 && ch <= 0xfaff) || (ch >= 0xfe10 && ch <= 0xfe19) ||
        (ch >= 0xfe30 && ch <= 0xfe6f) || (ch >= 0xff00 && ch <= 0xff60) || (ch >= 0xffe0 && ch <= 0xffe6) ||
        (ch >= 0x1f300 && ch <= 0x1f64f) || (ch >= 0x1f900 && ch <= 0x1f9ff) || (ch >= 0x20000 && ch <= 0x3fffd)) {
        return 2;
    }
    return 1;
}

}  // extern "C"

#endif  // _WIN32
