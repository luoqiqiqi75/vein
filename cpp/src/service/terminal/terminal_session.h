// terminal_session.h — per-connection REPL state
//
// TerminalSession inherits Session (root/current/send) and adds REPL-specific
// state (history, orphans, prompt). Shared by stdio and TCP listeners.
#pragma once

#include "../../util/session.h"

namespace ve {

class Data;
class Factory;

namespace service {

void registerReplCommands(Factory& f);

class VE_API TerminalSession : public Session
{
public:
    using AsyncOutputFn = std::function<void(const std::string&)>;

    struct Options {
        bool banner = true;
        bool title = true;
        bool prompt_color = true;
        std::string prompt_path_color = "\x1b[36m";
        std::string prompt_symbol_color = "\x1b[32m";

        Options() = default;
        explicit Options(const Data* config);
    };

    explicit TerminalSession(Data* root) : TerminalSession(root, Options{}) {}
    TerminalSession(Data* root, const Options& opts);
    ~TerminalSession();

    std::string execute(const std::string& line);
    std::string prompt() const;
    std::vector<std::string> complete(const std::string& partial);
    const std::vector<std::string>& history() const;
    std::vector<Data*>& orphans();

    void setAsyncOutput(AsyncOutputFn fn);
    bool useColor() const;

    bool isAssetMode() const;
    const std::string& assetPath() const;
    void setAssetMode(bool on);
    void setAssetPath(std::string path);

    bool shouldQuit() const;
    void requestQuit();

private:
    struct Private;
    std::unique_ptr<Private> _p;
};

} // namespace service
} // namespace ve
