#pragma once
#include "xenon/contracts.hpp"
#include <filesystem>
#include <string>

namespace xenon::setup {
inline std::wstring quote(const std::wstring& value) {
  std::wstring out = L"'";
  for (auto c : value) {
    out += c;
    if (c == L'\'') out += c;
  }
  return out + L"'";
}

// Printed, never executed by Xenon. Use absolute paths for both installed and
// source builds. The private config is created by the adapter after approval.
inline std::wstring command(const std::filesystem::path& directory, const std::string& nonce, bool toml) {
  if (nonce.empty() || nonce.find_first_not_of("0123456789abcdef") != std::string::npos) return {};
  auto node = directory / "runtime/node.exe";
  auto cli = directory / "adapter/dist/src/cli.js";
  if (directory.filename() == "Release" && directory.parent_path().filename() == "app" &&
      directory.parent_path().parent_path().filename() == "build" && !std::filesystem::exists(cli)) {
    auto root = directory.parent_path().parent_path().parent_path();
    node = root / "third_party/node/node.exe";
    cli = root / "adapter/dist/src/cli.js";
  }
  if (!std::filesystem::is_regular_file(node) || !std::filesystem::is_regular_file(cli)) return {};
  const std::wstring code(nonce.begin(), nonce.end());
  return L"& " + quote(node.wstring()) + L" " + quote(cli.wstring()) +
         L" pair --name 'Xenon host " + code + L"' --output (Join-Path $env:LOCALAPPDATA 'Xenon-host-" +
         code + L".json') --format " + (toml ? L"toml" : L"json");
}

inline std::string pending_request(const Json& pending, const std::string& name) {
  std::string id;
  for (const auto& request : pending) {
    if (request.value("name", "") != name) continue;
    if (!id.empty()) return {};  // never choose between duplicate requests
    id = request.value("requestId", "");
  }
  return id;
}
}  // namespace xenon::setup
