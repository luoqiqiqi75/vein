#pragma once

#include "terminal_line_editor.h"

namespace ve::service {

inline const char* banner()
{
    return
        "\n"
        R"(   .                 .                      )" "\n"
        R"(  / \               / \                     )""\n"
        R"(  \  \             /  /---------.           )""\n"
        R"(   \  \           /  / ,---------'          )""\n"
        R"(    \  \         /  A  \                    )""\n"
        R"(     \  \       /  / \  \                   )""\n"
        R"(      .  o     o  .   .  \_______.-.        )""\n"
        R"(       \  \   /  /     \  o-------`-'       )""\n"
        R"(        \  \ /  /       \  \                )""\n"
        R"(         \  v  /         \  \               )""\n"
        R"(          \   /           \  `----------.   )""\n"
        R"(           `-'             `-------------'  )""\n"
        "\n";
}

inline const char* title() {
    return
        "  Vein Terminal\n"
        "  Type 'help' for commands\n"
        "\n";
}

inline std::string renderEditorLine(const TerminalLineEditor& editor, bool new_line, bool use_ansi)
{
    std::string out = new_line ? "\n" : "\r";
    out += editor.renderedLine();

    if (use_ansi) {
        out += "\x1b[K";
        size_t back_cols = editor.cursorColsToEnd();
        if (back_cols > 0) {
            out += "\x1b[" + std::to_string(back_cols) + "D";
        }
    }
    return out;
}

} // namespace ve::service
