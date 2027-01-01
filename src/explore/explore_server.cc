#include "explore/explore_server.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>

namespace langwb::explore {

std::string content_type_for(const std::string &path) {
  auto ends = [&](const char *ext) {
    size_t n = std::strlen(ext);
    return path.size() >= n && path.compare(path.size() - n, n, ext) == 0;
  };
  if (ends(".html")) return "text/html; charset=utf-8";
  if (ends(".js")) return "text/javascript; charset=utf-8";
  if (ends(".css")) return "text/css; charset=utf-8";
  if (ends(".json")) return "application/json";
  return "text/plain; charset=utf-8";
}

namespace {

bool send_all(int fd, const std::string &data) {
  size_t off = 0;
  while (off < data.size()) {
    ssize_t n = ::send(fd, data.data() + off, data.size() - off, 0);
    if (n <= 0) {
      if (n < 0 && errno == EINTR) continue;
      return false;
    }
    off += static_cast<size_t>(n);
  }
  return true;
}

void respond(int fd, int status, const char *reason, const std::string &type,
             const std::string &body) {
  std::string head = "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\n" +
                     "Content-Type: " + type + "\r\n" +
                     "Content-Length: " + std::to_string(body.size()) + "\r\n" +
                     "Cache-Control: no-store\r\nConnection: close\r\n\r\n";
  if (send_all(fd, head)) send_all(fd, body);
}

// The path of a request line `GET /a/b?x HTTP/1.1`, without its leading '/'
// and query; empty when the request is not a GET.
std::string request_path(const std::string &req) {
  if (req.rfind("GET ", 0) != 0) return {};
  size_t end = req.find(' ', 4);
  std::string target = req.substr(4, end == std::string::npos ? std::string::npos : end - 4);
  if (size_t q = target.find_first_of("?#"); q != std::string::npos) target.resize(q);
  while (!target.empty() && target.front() == '/') target.erase(0, 1);
  if (target.empty() || target.back() == '/') target += "index.html";
  return target;
}

}  // namespace

bool serve_site(const Site &site, int port, std::string *err) {
  ::signal(SIGPIPE, SIG_IGN);
  int ls = ::socket(AF_INET, SOCK_STREAM, 0);
  if (ls < 0) {
    if (err) *err = std::string("socket: ") + std::strerror(errno);
    return false;
  }
  int one = 1;
  ::setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  // never beyond this machine
  addr.sin_port = htons(static_cast<uint16_t>(port));
  if (::bind(ls, reinterpret_cast<sockaddr *>(&addr), sizeof addr) < 0 || ::listen(ls, 16) < 0) {
    if (err) *err = "cannot listen on port " + std::to_string(port) + ": " + std::strerror(errno);
    ::close(ls);
    return false;
  }
  socklen_t len = sizeof addr;
  ::getsockname(ls, reinterpret_cast<sockaddr *>(&addr), &len);
  std::printf("langwb explore: http://127.0.0.1:%d/ (Ctrl-C to stop)\n", ntohs(addr.sin_port));
  std::fflush(stdout);
  for (;;) {
    int fd = ::accept(ls, nullptr, nullptr);
    if (fd < 0) {
      if (errno == EINTR) continue;
      break;
    }
    // Bound each client socket so an idle browser preconnect cannot stall
    // the single-threaded server indefinitely.
    struct timeval tv{};
    tv.tv_sec = 5;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    std::string req;
    char buf[4096];
    while (req.find("\r\n\r\n") == std::string::npos && req.size() < 65536) {
      ssize_t n = ::recv(fd, buf, sizeof buf, 0);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) break;
      req.append(buf, static_cast<size_t>(n));
    }
    std::string path = request_path(req);
    if (path.empty()) {
      respond(fd, 405, "Method Not Allowed", "text/plain", "GET only\n");
    } else if (path.find("..") != std::string::npos) {
      respond(fd, 404, "Not Found", "text/plain", "not found\n");
    } else if (std::optional<SiteFile> f = site(path)) {
      respond(fd, 200, "OK", f->content_type, f->body);
    } else {
      respond(fd, 404, "Not Found", "text/plain", "not found: " + path + "\n");
    }
    ::close(fd);
  }
  ::close(ls);
  return true;
}

bool export_site(const Site &site, const std::vector<std::string> &paths, const std::string &dir,
                 std::string *err) {
  namespace fs = std::filesystem;
  for (const std::string &p : paths) {
    std::optional<SiteFile> f = site(p);
    if (!f) {
      if (err) *err = "no page for " + p;
      return false;
    }
    fs::path out = fs::path(dir) / p;
    std::error_code ec;
    fs::create_directories(out.parent_path(), ec);
    std::ofstream os(out, std::ios::binary);
    os.write(f->body.data(), static_cast<std::streamsize>(f->body.size()));
    if (!os) {
      if (err) *err = "cannot write " + out.string();
      return false;
    }
  }
  return true;
}

}  // namespace langwb::explore
