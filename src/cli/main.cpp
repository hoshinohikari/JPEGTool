#include <argparse/argparse.hpp>
#include <glaze/glaze.hpp>
#include <spdlog/spdlog.h>

#include "jpegtool/version.hpp"

#include <iostream>
#include <string>

struct VersionReport {
  std::string application{"JPEGTool"};
  std::string version;
};

int main(int argc, char* argv[]) {
  argparse::ArgumentParser program(
      "jpegtool", std::string{jpegtool::version()},
      argparse::default_arguments::none);

  program.add_argument("-h", "--help")
      .flag()
      .help("Show this help message and exit.");
  program.add_argument("--version")
      .flag()
      .help("Show the JPEGTool version and exit.");
  program.add_argument("--json")
      .flag()
      .help("Write version information as JSON.");
  program.add_argument("--verbose")
      .flag()
      .help("Enable diagnostic logging.");

  try {
    program.parse_args(argc, argv);
  } catch (const std::exception& error) {
    spdlog::error("{}", error.what());
    std::cerr << program;
    return 2;
  }

  if (program.get<bool>("--help")) {
    std::cout << program;
    return 0;
  }

  if (program.get<bool>("--verbose")) {
    spdlog::set_level(spdlog::level::debug);
    spdlog::debug("Verbose diagnostics enabled.");
  }

  if (program.get<bool>("--version")) {
    if (!program.get<bool>("--json")) {
      std::cout << "JPEGTool " << jpegtool::version() << '\n';
      return 0;
    }

    const VersionReport report{
        .application = "JPEGTool",
        .version = std::string{jpegtool::version()},
    };
    std::string json;
    const auto error = glz::write_json(report, json);
    if (error) {
      spdlog::error("Failed to serialize version information as JSON.");
      return 6;
    }

    std::cout << json << '\n';
    return 0;
  }

  if (argc == 1) {
    std::cout << program;
    return 0;
  }

  spdlog::error("No command is available yet. See --help.");
  return 2;
}
