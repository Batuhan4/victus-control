#ifndef VICTUS_SOCKET_HPP
#define VICTUS_SOCKET_HPP

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

#ifndef VICTUS_SOCKET_PATH
#define VICTUS_SOCKET_PATH "/run/victus-control/victus_backend.sock"
#endif

enum ServerCommands
{
  GET_FAN_SPEED,
  SET_FAN_SPEEDS,
  GET_FAN_SPEEDS_RESULT,
  SET_FAN_MODE,
  GET_FAN_MODE,
  GET_FAN_TARGET_SUPPORT,
  GET_MANUAL_FAN_TARGET,
  GET_KEYBOARD_COLOR,
  SET_KEYBOARD_COLOR,
  SET_KEYBOARD_ZONE_COLOR,
  GET_KEYBOARD_ZONE_COLOR,
  GET_KBD_BRIGHTNESS,
  SET_KBD_BRIGHTNESS,
  GET_KBD_EFFECT,
  SET_KBD_EFFECT,
  GET_KBD_EFFECT_COLOR,
  GET_KEYBOARD_TYPE,
  GET_CPU_TEMP,
  GET_GPU_TEMP,
  GET_GPU_USAGE,
  GET_GPU_VRAM
};

// What stands between this app and the backend, so the window can say what to
// do about it rather than show a row of blanks.
enum class BackendLink
{
  Unknown,       // nothing has been asked yet
  Connected,
  NotRunning,    // no socket, or nobody listening on it
  NoPermission,  // the socket is there but this user may not open it
  NoAnswer       // connected, but the reply never came
};

// One connection to victus-backend and the thread that talks on it.
//
// Requests are answered strictly in the order they were made. request() only
// queues, so a slow backend (GET_GPU_TEMP can take seconds while nvidia-smi
// wakes the GPU) never holds up the window.
class VictusSocketClient
{
public:
  using Reply = std::function<void(const std::string &)>;

  explicit VictusSocketClient(const std::string &socket_path);

  // Waits for the command in progress and sends the settings still queued, so
  // closing the window right after a click does not lose the click.
  ~VictusSocketClient();

  // `on_reply` runs on the GTK main thread, and not at all once this client is
  // gone. May be empty.
  void request(ServerCommands type, const std::string &arguments = "", Reply on_reply = {});

  BackendLink link() const { return link_state.load(); }

private:
  struct Job
  {
    std::string line;
    Reply on_reply;
  };

  void work(std::weak_ptr<bool> still_alive);
  std::string deliver(const std::string &line);
  std::string send_command(const std::string &command, bool may_reconnect = true);
  bool connect_to_server();
  void close_socket();

  std::string socket_path;
  std::unordered_map<ServerCommands, std::string> command_prefix_map;
  std::atomic<BackendLink> link_state{BackendLink::Unknown};
  int sockfd;   // used by the worker thread only

  std::mutex queue_mutex;
  std::condition_variable queue_changed;
  std::deque<Job> queue;
  bool stopping = false;

  // Replies on their way to the main thread hold a weak reference to this.
  std::shared_ptr<bool> alive;
  std::thread worker;
};

#endif // VICTUS_SOCKET_HPP
