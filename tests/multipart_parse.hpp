// Test helper: splits a multipart/form-data body into its parts.
#pragma once

#include <stdexcept>
#include <string>
#include <vector>

namespace pipecat_test {

struct Part {
  std::string name;
  std::string filename;
  std::string content_type;
  std::string data;
};

inline std::string param(const std::string& header, const std::string& key) {
  auto at = header.find(key + "=\"");
  if (at == std::string::npos) return {};
  at += key.size() + 2;
  return header.substr(at, header.find('"', at) - at);
}

/// Splits a multipart body on its boundary. Throws if the framing is wrong.
inline std::vector<Part> parse_multipart(const std::string& content_type, const std::string& body) {
  auto b = content_type.find("boundary=");
  if (b == std::string::npos) throw std::runtime_error("no boundary in: " + content_type);
  std::string delimiter = "--" + content_type.substr(b + 9);
  std::vector<Part> parts;
  size_t pos = body.find(delimiter);
  if (pos != 0) throw std::runtime_error("body does not start with the boundary");
  while (true) {
    pos += delimiter.size();
    if (body.compare(pos, 2, "--") == 0) {
      if (body.compare(pos + 2, 2, "\r\n") != 0) throw std::runtime_error("missing final CRLF");
      break;
    }
    if (body.compare(pos, 2, "\r\n") != 0) throw std::runtime_error("missing CRLF after boundary");
    pos += 2;
    auto headers_end = body.find("\r\n\r\n", pos);
    if (headers_end == std::string::npos) throw std::runtime_error("unterminated part headers");
    Part part;
    std::string headers = body.substr(pos, headers_end - pos);
    part.name = param(headers, "name");
    part.filename = param(headers, "filename");
    if (auto ct = headers.find("Content-Type: "); ct != std::string::npos) {
      auto end = headers.find("\r\n", ct);
      part.content_type = headers.substr(ct + 14, end == std::string::npos ? end : end - ct - 14);
    }
    size_t data_start = headers_end + 4;
    size_t next = body.find("\r\n" + delimiter, data_start);
    if (next == std::string::npos) throw std::runtime_error("unterminated part");
    part.data = body.substr(data_start, next - data_start);
    parts.push_back(std::move(part));
    pos = next + 2;
  }
  return parts;
}

}  // namespace pipecat_test
