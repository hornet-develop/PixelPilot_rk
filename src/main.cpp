#include "app/application.hpp"
#include "config/command_line.hpp"
#include "config/config.hpp"

#include <utility>

int main(int argc, char **argv)
{
    Config config;
    const auto config_path = findConfigPath(argc, argv);
    if (!config_path.empty() && !loadConfigFile(config_path, config)) {
        return -1;
    }

    const auto command_line_result = parseCommandLine(argc, argv, config);
    if (command_line_result == CommandLineResult::ExitSuccess) {
        return 0;
    }
    if (command_line_result == CommandLineResult::Error) {
        return -1;
    }
    const bool print_modelist = command_line_result == CommandLineResult::PrintModeList;

    Application app(std::move(config), print_modelist);
    return app.run();
}
