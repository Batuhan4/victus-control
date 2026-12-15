#include "socket.hpp"
#include <cstdint>
#include <glib.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#include <iostream>
#include <cstring>
#include <sstream>
#include <vector>
#include <cerrno>

bool send_all(int socket, const void *buffer, size_t length) {
  const char *ptr = static_cast<const char *>(buffer);
  while (length > 0) {
    ssize_t bytes_sent = send(socket, ptr, length, MSG_NOSIGNAL);
    if (bytes_sent < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (bytes_sent == 0) return false;
    ptr += bytes_sent;
    length -= static_cast<size_t>(bytes_sent);
  }
  return true;
}

bool read_all(int socket, void *buffer, size_t length) {
  char *ptr = static_cast<char *>(buffer);
  while (length > 0) {
    ssize_t bytes_read = recv(socket, ptr, length, 0);
    if (bytes_read < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (bytes_read == 0) return false;
    ptr += bytes_read;
    length -= static_cast<size_t>(bytes_read);
  }
  return true;
}

bool send_u32_le(int socket, uint32_t value) {
  unsigned char bytes[4] = {
      static_cast<unsigned char>(value & 0xFF),
      static_cast<unsigned char>((value >> 8) & 0xFF),
      static_cast<unsigned char>((value >> 16) & 0xFF),
      static_cast<unsigned char>((value >> 24) & 0xFF),
  };
  return send_all(socket, bytes, sizeof(bytes));
}

bool read_u32_le(int socket, uint32_t *value) {
  if (!value)
    return false;

  unsigned char bytes[4];
  if (!read_all(socket, bytes, sizeof(bytes)))
    return false;

  *value = static_cast<uint32_t>(bytes[0]) |
           (static_cast<uint32_t>(bytes[1]) << 8) |
           (static_cast<uint32_t>(bytes[2]) << 16) |
           (static_cast<uint32_t>(bytes[3]) << 24);
  return true;
}


namespace {

// Longer than anything the backend does on purpose: SET_FAN_SPEED for fan 2
// waits out a 10 s gap after fan 1.
constexpr int kReplyTimeoutSeconds = 30;

struct Delivery {
  std::weak_ptr<bool> alive;
  VictusSocketClient::Reply on_reply;
  std::string reply;
};

bool changes_a_setting(const std::string &line) { return line.rfind("SET_", 0) == 0; }

} // namespace

VictusSocketClient::VictusSocketClient(const std::string &path)
    : socket_path(path), sockfd(-1), alive(std::make_shared<bool>(true))
{
  command_prefix_map = {
      {GET_FAN_SPEED, "GET_FAN_SPEED"},
      {SET_FAN_SPEEDS, "SET_FAN_SPEEDS"},
      {GET_FAN_SPEEDS_RESULT, "GET_FAN_SPEEDS_RESULT"},
      {SET_FAN_MODE, "SET_FAN_MODE"},
      {GET_FAN_MODE, "GET_FAN_MODE"},
      {GET_FAN_TARGET_SUPPORT, "GET_FAN_TARGET_SUPPORT"},
      {GET_MANUAL_FAN_TARGET, "GET_MANUAL_FAN_TARGET"},
      {GET_KEYBOARD_COLOR, "GET_KEYBOARD_COLOR"},
      {SET_KEYBOARD_COLOR, "SET_KEYBOARD_COLOR"},
      {SET_KEYBOARD_ZONE_COLOR, "SET_KEYBOARD_ZONE_COLOR"},
      {GET_KEYBOARD_ZONE_COLOR, "GET_KEYBOARD_ZONE_COLOR"},
      {GET_KBD_BRIGHTNESS, "GET_KBD_BRIGHTNESS"},
      {SET_KBD_BRIGHTNESS, "SET_KBD_BRIGHTNESS"},
      {GET_KBD_EFFECT, "GET_KBD_EFFECT"},
      {SET_KBD_EFFECT, "SET_KBD_EFFECT"},
      {GET_KBD_EFFECT_COLOR, "GET_KBD_EFFECT_COLOR"},
      {GET_KEYBOARD_TYPE, "GET_KEYBOARD_TYPE"},
      {GET_CPU_TEMP, "GET_CPU_TEMP"},
      {GET_GPU_TEMP, "GET_GPU_TEMP"},
      {GET_GPU_USAGE, "GET_GPU_USAGE"},
      {GET_GPU_VRAM, "GET_GPU_VRAM"},
  };

  // The worker connects on the first command.
  worker = std::thread(&VictusSocketClient::work, this, std::weak_ptr<bool>(alive));
}

VictusSocketClient::~VictusSocketClient()
{
  alive.reset();
  {
    std::lock_guard<std::mutex> lock(queue_mutex);
    stopping = true;
  }
  queue_changed.notify_all();
  worker.join();
  close_socket();
}

void VictusSocketClient::request(ServerCommands type, const std::string &arguments, Reply on_reply)
{
  std::string line = command_prefix_map.at(type);
  if (!arguments.empty())
    line += " " + arguments;

  {
    std::lock_guard<std::mutex> lock(queue_mutex);
    queue.push_back({std::move(line), std::move(on_reply)});
  }
  queue_changed.notify_one();
}

void VictusSocketClient::work(std::weak_ptr<bool> still_alive)
{
  for (;;) {
    Job job;
    {
      std::unique_lock<std::mutex> lock(queue_mutex);
      queue_changed.wait(lock, [this] { return stopping || !queue.empty(); });

      // Nobody is left to read an answer, but a setting still has to arrive.
      while (stopping && !queue.empty() && !changes_a_setting(queue.front().line))
        queue.pop_front();
      if (queue.empty())
        return;

      job = std::move(queue.front());
      queue.pop_front();
    }

    std::string reply = deliver(job.line);
    if (changes_a_setting(job.line))
      std::cout << job.line << " -> " << reply << std::endl;

    if (!job.on_reply)
      continue;
    g_idle_add(
        +[](gpointer data) -> gboolean {
          std::unique_ptr<Delivery> delivery(static_cast<Delivery *>(data));
          if (delivery->alive.lock())
            delivery->on_reply(delivery->reply);
          return G_SOURCE_REMOVE;
        },
        new Delivery{still_alive, std::move(job.on_reply), std::move(reply)});
  }
}

// Sends one command. A backend from before the two-fan commands refuses them
// without doing anything, and then gets the single steps instead. They follow
// each other at once: that backend keeps the gap itself, and drops fan 2 when
// the mode changes meanwhile. It answers nothing else for those ten seconds.
// After a lost connection the rest is dropped: a restarted backend may be in
// another mode by then.
std::string VictusSocketClient::deliver(const std::string &line)
{
  std::string reply = send_command(line);

  std::istringstream words(line);
  std::string command, mode, fan1_rpm, fan2_rpm;
  words >> command;
  if (command == "SET_FAN_MODE")
    words >> mode;
  else if (command != "SET_FAN_SPEEDS")
    return reply;
  words >> fan1_rpm >> fan2_rpm;
  if (fan2_rpm.empty() || (reply != "ERROR: Unknown command" &&
                           reply.rfind("ERROR: Invalid fan mode", 0) != 0))
    return reply;

  reply = mode.empty() ? "OK" : send_command("SET_FAN_MODE " + mode);
  if (reply == "OK")
    reply = send_command("SET_FAN_SPEED 1 " + fan1_rpm, false);
  if (reply != "OK")
    return reply;
  {
    // Not worth the wait when something newer is in line already.
    std::lock_guard<std::mutex> lock(queue_mutex);
    for (const Job &job : queue) {
      if (job.line.rfind("SET_FAN_", 0) == 0)
        return "ERROR: Replaced by a newer choice";
    }
  }
  return send_command("SET_FAN_SPEED 2 " + fan2_rpm, false);
}

bool VictusSocketClient::connect_to_server()
{
  if (sockfd != -1) {
    return true;
  }

  sockfd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (sockfd == -1)
	{
    std::cerr << "Cannot create socket: " << strerror(errno) << std::endl;
    return false;
  }

  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  strncpy(addr.sun_path, socket_path.c_str(), sizeof(addr.sun_path) - 1);

	if (connect(sockfd, (struct sockaddr *)&addr, sizeof(addr)) == -1)
	{
    const int reason = errno;
    const BackendLink state = (reason == EACCES || reason == EPERM)
                                  ? BackendLink::NoPermission
                                  : BackendLink::NotRunning;
    // Said once, not on every retry.
    if (link_state.exchange(state) != state)
      std::cerr << "Failed to connect to the server: " << strerror(reason) << std::endl;
    close(sockfd);
    sockfd = -1;
    return false;
  }

  struct timeval timeout = {kReplyTimeoutSeconds, 0};
  setsockopt(sockfd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

  std::cout << "Connection to server successful." << std::endl;
  return true;
}

void VictusSocketClient::close_socket()
{
  if (sockfd != -1) {
    close(sockfd);
    sockfd = -1;
  }
}

std::string VictusSocketClient::send_command(const std::string &command, bool may_reconnect)
{
  const uint32_t len = static_cast<uint32_t>(command.length());

  // A backend that was restarted leaves a dead connection behind, which shows
  // on the first write. Nothing was delivered then, so trying once more on a
  // new connection is safe.
  bool sent = false;
  for (int attempt = 0; attempt < 2 && !sent; attempt++) {
    if ((!may_reconnect && sockfd == -1) || !connect_to_server())
      return "ERROR: No server connection";
    sent = send_u32_le(sockfd, len) && send_all(sockfd, command.c_str(), len);
    if (!sent)
      close_socket();
  }
  if (!sent) {
    link_state = BackendLink::NotRunning;
    return "ERROR: Failed to send command";
  }

  auto give_up = [this](const char *why) {
    const bool timed_out = (errno == EAGAIN || errno == EWOULDBLOCK);
    link_state = timed_out ? BackendLink::NoAnswer : BackendLink::NotRunning;
    std::cerr << why << ", closing socket." << std::endl;
    close_socket();
    return std::string("ERROR: ") + why;
  };

  errno = 0;
  uint32_t response_len = 0;
  if (!read_u32_le(sockfd, &response_len))
    return give_up("Failed to read response length");

  if (response_len > 4096) // Sanity check
    return give_up("Response too long");

  std::vector<char> buffer(response_len);
  if (!read_all(sockfd, buffer.data(), response_len))
    return give_up("Failed to read response");

  link_state = BackendLink::Connected;
  return std::string(buffer.begin(), buffer.end());
}
