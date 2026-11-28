#include "runtime.hpp"

#include "config.hpp"
#include "device.hpp"
#include "renderer.hpp"
#include "status_source.hpp"
#include "assets.hpp"
#include "oan.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <optional>
#include <vector>
#include <signal.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <string>
#include <string_view>
#include <span>
#include <thread>
#include <unordered_map>
#include <time.h>
#include <unistd.h>
#include <utility>
#include <poll.h>

namespace onekvm::oled {

Clock::time_point monotonicNow() {
  timespec ts{};
  if (clock_gettime(CLOCK_MONOTONIC_RAW, &ts) != 0 &&
      clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
    return Clock::now();
  return Clock::time_point(std::chrono::seconds(ts.tv_sec) +
                           std::chrono::nanoseconds(ts.tv_nsec));
}

uint64_t waitTimeoutUsec(Clock::time_point now, Clock::time_point deadline) {
  if (deadline <= now)
    return 0;
  const auto timeout =
      std::chrono::duration_cast<std::chrono::microseconds>(deadline - now)
          .count();
  return static_cast<uint64_t>(std::max<int64_t>(1, timeout));
}

bool LiveIndicator::update(bool enabled, Clock::time_point now) {
  const bool previous = on_;
  if (!enabled) {
    on_ = true;
    deadline_ = Clock::time_point::max();
  } else if (deadline_ == Clock::time_point::max()) {
    deadline_ = now + 1s;
  } else if (now >= deadline_) {
    // Keep the cadence through status events and delayed playback, without
    // replaying missed ticks as a burst of writes.
    const auto ticks = (now - deadline_) / 1s + 1;
    if (ticks % 2 != 0)
      on_ = !on_;
    deadline_ += ticks * 1s;
  }
  return on_ != previous;
}

std::atomic_bool stopped = false;
extern "C" void stopSignal(int) { stopped.store(true); }

struct Options {
  std::optional<std::string> device;
  std::optional<int> address;
  std::string config;
  std::string profile;
  std::string hardware;
  std::chrono::milliseconds shiftInterval = 60s;
  bool once = false;
  bool health = false;
  bool controller = false;
  bool off = false;
  bool assetsServer = false;
  int playbackWake = -1;
};

std::string defaultConfigPath() {
  const char *directory = std::getenv("ONEKVM_EXTENSION_CONFIG");
  if (directory != nullptr && *directory != '\0')
    return std::string(directory) + "/config.json";
  return "/run/onekvm/extensions/nanokvm-oled/config.json";
}

std::string defaultMachineProfilePath() {
  const char *path = std::getenv("ONEKVM_MACHINE_PROFILE_PATH");
  if (path != nullptr && *path != '\0')
    return path;
  return "/usr/share/onekvm/machine.json";
}

std::string defaultMachineHardwarePath() {
  const char *path = std::getenv("ONEKVM_MACHINE_HARDWARE_PATH");
  if (path != nullptr && *path != '\0')
    return path;
  return "/run/onekvm/hardware.json";
}

bool resolveDisplayProfile(const Options &options, DisplayProfile &profile,
                           std::string &error) {
  if (!loadDisplayProfile(options.profile, options.hardware, profile, error))
    return false;
  if (options.device.has_value())
    profile.device = *options.device;
  if (options.address.has_value())
    profile.address = *options.address;
  return true;
}

std::string defaultFontPath() {
  std::array<char, 4096> path{};
  const ssize_t length = ::readlink("/proc/self/exe", path.data(), path.size() - 1);
  if (length <= 0)
    return "fonts/font-cjk-12.bin";
  const std::string executable(path.data(), static_cast<std::size_t>(length));
  const std::size_t slash = executable.find_last_of('/');
  if (slash == std::string::npos)
    return "fonts/font-cjk-12.bin";
  return executable.substr(0, slash) + "/../web/font-cjk-12.js";
}

bool parseInteger(std::string_view value, int &output) {
  if (value.empty())
    return false;
  char *end = nullptr;
  errno = 0;
  const std::string copy(value);
  const long parsed = std::strtol(copy.c_str(), &end, 0);
  if (errno != 0 || end == nullptr || *end != '\0' ||
      parsed < std::numeric_limits<int>::min() ||
      parsed > std::numeric_limits<int>::max())
    return false;
  output = static_cast<int>(parsed);
  return true;
}

bool parseOptions(int argc, char **argv, Options &options, std::string &error) {
  options.config = defaultConfigPath();
  options.profile = defaultMachineProfilePath();
  options.hardware = defaultMachineHardwarePath();
  for (int index = 1; index < argc; ++index) {
    const std::string_view argument(argv[index]);
    auto value = [&](std::string_view name) -> const char * {
      if (index + 1 >= argc) {
        error = std::string(name) + " requires a value";
        return nullptr;
      }
      return argv[++index];
    };
    if (argument == "--device") {
      const char *next = value(argument);
      if (next == nullptr)
        return false;
      options.device = std::string(next);
    } else if (argument == "--address") {
      const char *next = value(argument);
      int address = 0;
      if (next == nullptr || !parseInteger(next, address) || address < 0 ||
          address > 0x7f) {
        error = "invalid OLED address";
        return false;
      }
      options.address = address;
    } else if (argument == "--config") {
      const char *next = value(argument);
      if (next == nullptr)
        return false;
      options.config = next;
    } else if (argument == "--profile") {
      const char *next = value(argument);
      if (next == nullptr)
        return false;
      options.profile = next;
    } else if (argument == "--hardware-profile") {
      const char *next = value(argument);
      if (next == nullptr)
        return false;
      options.hardware = next;
    } else if (argument == "--shift-interval") {
      const char *next = value(argument);
      int seconds = 0;
      if (next == nullptr || !parseInteger(next, seconds) || seconds <= 0) {
        error = "shift interval must be positive seconds";
        return false;
      }
      options.shiftInterval = std::chrono::seconds(seconds);
    } else if (argument == "--once")
      options.once = true;
    else if (argument == "--health")
      options.health = true;
    else if (argument == "--controller")
      options.controller = true;
    else if (argument == "--off")
      options.off = true;
    else if (argument == "--assets-server")
      options.assetsServer = true;
    else {
      error = "unknown argument " + std::string(argument);
      return false;
    }
  }
  return true;
}

bool runHealth(const Options &options, std::string &error) {
  DisplayProfile profile;
  if (!resolveDisplayProfile(options, profile, error))
    return false;
  Config config;
  std::string raw;
  if (!loadConfig(options.config, config, raw, error, profile.width,
                  profile.height))
    return false;
  Device device(profile);
  if (!openDisplay(device, profile.device, profile.address, 2s, error))
    return false;
  device.close();
  StateSource source;
  if (!source.connect(error))
    return false;
  const auto deadline = Clock::now() + 3s;
  while (!source.available() && Clock::now() < deadline) {
    if (!source.process(error))
      return false;
    if (source.available())
      break;
    std::string ignored;
    (void)source.refresh(ignored);
    if (source.available())
      break;
    if (!source.waitUntil(std::min(deadline, Clock::now() + 1s), error))
      return false;
  }
  if (!source.available()) {
    error = "wait for OneKVM D-Bus status timed out";
    return false;
  }
  return true;
}

bool validPlaybackName(std::string_view name) {
  return name.size() > 4 && name.size() <= 96 && name.ends_with(".oan") &&
         std::all_of(name.begin(), name.end(), [](char c) {
           return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
         });
}

bool readPlaybackRequest(const std::filesystem::path &requestPath,
                         std::string &name) {
  auto pending = requestPath;
  pending += ".active";
  std::error_code error;
  std::filesystem::rename(requestPath, pending, error);
  if (error)
    return false;
  std::ifstream file(pending);
  std::getline(file, name);
  std::filesystem::remove(pending, error);
  return validPlaybackName(name);
}

uint8_t reverseBits(uint8_t value) {
  value = static_cast<uint8_t>((value >> 4) | (value << 4));
  value = static_cast<uint8_t>(((value & 0xcc) >> 2) | ((value & 0x33) << 2));
  return static_cast<uint8_t>(((value & 0xaa) >> 1) | ((value & 0x55) << 1));
}

bool frameToCanvas(std::span<const unsigned char> bytes, int width, int height,
                   int displayWidth, int displayHeight, int rotation,
                   Canvas &output, std::string &error) {
  const std::size_t frameBytes = static_cast<std::size_t>(width) * height / 8;
  if (bytes.size() != frameBytes) {
    error = "could not read OLED animation";
    return false;
  }
  output = Canvas(displayWidth, displayHeight);
  const int originX = (displayWidth - width) / 2;
  const int originY = (displayHeight - height) / 2;
  // OAN frames use the same page-major byte layout as SSD1306 RAM. For the
  // two common landscape orientations, copy whole pages instead of visiting
  // every pixel and rebuilding the bit mask one pixel at a time.
  if ((rotation == 0 || rotation == 180) && originX >= 0 && originY >= 0 &&
      originX + width <= displayWidth && originY + height <= displayHeight &&
      (originY % 8) == 0) {
    auto &target = output.mutableData();
    const int sourcePages = height / 8;
    if (rotation == 0) {
      for (int page = 0; page < sourcePages; ++page)
        std::copy(bytes.begin() + page * width,
                  bytes.begin() + (page + 1) * width,
                  target.begin() + (originY / 8 + page) * displayWidth + originX);
    } else {
      const int displayPages = displayHeight / 8;
      for (int page = 0; page < sourcePages; ++page) {
        const int targetPage = displayPages - 1 - (originY / 8 + page);
        for (int x = 0; x < width; ++x) {
          const int targetX = displayWidth - 1 - (originX + x);
          target[static_cast<std::size_t>(targetPage * displayWidth + targetX)] =
              reverseBits(bytes[static_cast<std::size_t>(page * width + x)]);
        }
      }
    }
    return true;
  }
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      if ((bytes[static_cast<std::size_t>((y >> 3) * width + x)] &
           (1U << (y & 7))) == 0)
        continue;
      const int logicalX = originX + x;
      const int logicalY = originY + y;
      int targetX = logicalX;
      int targetY = logicalY;
      if (rotation == 90) { targetX = displayWidth - 1 - logicalY; targetY = logicalX; }
      else if (rotation == 180) { targetX = displayWidth - 1 - logicalX; targetY = displayHeight - 1 - logicalY; }
      else if (rotation == 270) { targetX = logicalY; targetY = displayHeight - 1 - logicalX; }
      output.set(targetX, targetY);
    }
  }
  return true;
}

bool showPixels(Device &device, const DisplayProfile &profile, int rotation,
                std::span<const unsigned char> bytes, int width, int height,
                std::optional<Canvas> &previous, std::string &error) {
  Canvas canvas;
  if (!frameToCanvas(bytes, width, height, profile.width, profile.height,
                     rotation, canvas, error))
    return false;
  if (previous.has_value()) {
    if (!device.showChanged(*previous, canvas, error))
      return false;
  } else if (!device.show(canvas, error)) {
    return false;
  }
  previous = std::move(canvas);
  return true;
}

void waitDelay(Clock::time_point started, uint16_t delay_ms) {
  const auto elapsed = Clock::now() - started;
  const auto period = std::chrono::milliseconds(delay_ms);
  if (elapsed < period)
    std::this_thread::sleep_for(period - elapsed);
}

bool playAsset(const std::filesystem::path &assetPath, Device &device,
               const DisplayProfile &profile, int rotation, std::string &error) {
  std::error_code fileError;
  const auto size = std::filesystem::file_size(assetPath, fileError);
  std::ifstream file(assetPath, std::ios::binary);
  OanInfo info{};
  std::vector<unsigned char> pixels;
  std::vector<OanEvent> events;
  if (fileError || !loadOan(file, size, info, pixels, events)) {
    error = "invalid OLED animation";
    return false;
  }
  if (info.width > kMaxWidth || info.height > kMaxHeight) {
    error = "invalid OLED animation header";
    return false;
  }
  std::vector<unsigned char> buf(info.frame_bytes, 0);
  std::optional<Canvas> previous;
  bool have = false;
  uint32_t pc = 0;
  unsigned guard = 0;
  while (pc < events.size() && !stopped.load() &&
         guard++ < 16U * 1024U * 1024U) {
    const OanEvent &event = events[pc];
    if (event.op == kOanOpLoop) {
      if (event.arg >= events.size())
        break;
      pc = event.arg;
      continue;
    }
    const auto frameStart = Clock::now();
    if (event.op == kOanOpFrame) {
      if (event.frame_index < 0)
        break;
      const std::size_t offset =
          static_cast<std::size_t>(event.frame_index) * info.frame_bytes;
      if (offset + info.frame_bytes > pixels.size()) {
        error = "could not read OLED animation";
        return false;
      }
      std::memcpy(buf.data(), pixels.data() + offset, info.frame_bytes);
      have = true;
      if (!showPixels(device, profile, rotation,
                      std::span<const unsigned char>(buf.data(), info.frame_bytes),
                      info.width, info.height, previous, error))
        return false;
    } else if (event.op == kOanOpInvertX && have) {
      oanInvertX(buf.data(), info.width, info.height, event.arg);
      if (!showPixels(device, profile, rotation,
                      std::span<const unsigned char>(buf.data(), info.frame_bytes),
                      info.width, info.height, previous, error))
        return false;
    } else if (event.op == kOanOpInvertY && have) {
      oanInvertY(buf.data(), info.width, info.height, event.arg);
      if (!showPixels(device, profile, rotation,
                      std::span<const unsigned char>(buf.data(), info.frame_bytes),
                      info.width, info.height, previous, error))
        return false;
    } else if (event.op != kOanOpSleep) {
      error = "invalid OLED animation";
      return false;
    }
    waitDelay(frameStart, event.delay_ms);
    ++pc;
  }
  return !stopped.load();
}

int deviceRotation(const DisplayProfile &profile, int rotation) {
  /* C906L already programs Cube SSD1306 remap/COM. Do not add another 180°. */
  (void)profile;
  return rotation;
}

struct CachedAnimation {
  int width = 0;
  int height = 0;
  uint32_t duration_ms = 0;
  uint32_t loop_index = kOanNoLoop;
  std::size_t frame_bytes = 0;
  std::vector<unsigned char> data;
  std::vector<OanStep> steps;
};

bool loadAnimation(const std::filesystem::path &path, CachedAnimation &output) {
  std::error_code fileError;
  const auto size = std::filesystem::file_size(path, fileError);
  std::ifstream file(path, std::ios::binary);
  OanInfo info{};
  std::vector<unsigned char> source;
  std::vector<OanEvent> events;
  if (fileError || !loadOan(file, size, info, source, events))
    return false;
  if (info.width > kMaxWidth || info.height > kMaxHeight)
    return false;
  if (!expandOanRaster(info, source, events, output.data, output.steps,
                       output.loop_index))
    return false;
  output.width = info.width;
  output.height = info.height;
  output.duration_ms = oanRasterDuration(output.steps);
  output.frame_bytes = info.frame_bytes;
  return true;
}

void updateAnimationLayers(
    Config &config, const std::filesystem::path &assetRoot, uint64_t tick,
    std::unordered_map<std::string, CachedAnimation> &cache) {
  for (Element &element : config.layout.elements) {
    if (element.hidden || element.type != "animation" || element.asset.empty())
      continue;
    auto found = cache.find(element.asset);
    if (found == cache.end()) {
      CachedAnimation animation;
      if (!loadAnimation(assetRoot / element.asset, animation)) {
        cache.emplace(element.asset, CachedAnimation{});
        element.pixels.clear();
        continue;
      }
      found = cache.emplace(element.asset, std::move(animation)).first;
    }
    CachedAnimation &animation = found->second;
    if (animation.steps.empty() || animation.duration_ms == 0 ||
        animation.frame_bytes == 0) {
      element.pixels.clear();
      continue;
    }
    /* Index from the 30 Hz apply tick, not CLOCK_MONOTONIC. A 50 ms
     * coarse clock repeats the same OAN frame and drops seq to 20/s. */
    const uint64_t elapsed_ms = tick * 1000U / 30U;
    const int frame = oanFrameAt(animation.steps, animation.duration_ms,
                                 animation.loop_index, elapsed_ms);
    if (frame < 0) {
      element.pixels.clear();
      continue;
    }
    const std::size_t frameBytes = animation.frame_bytes;
    const std::size_t offset = static_cast<std::size_t>(frame) * frameBytes;
    if (offset + frameBytes > animation.data.size()) {
      element.pixels.clear();
      continue;
    }
    element.width = animation.width;
    element.height = animation.height;
    element.pixels.assign(
        reinterpret_cast<const char *>(animation.data.data() + offset),
        reinterpret_cast<const char *>(animation.data.data() + offset +
                                       frameBytes));
  }
}

bool hasAnimationLayers(const Config &config) {
  return std::any_of(config.layout.elements.begin(), config.layout.elements.end(),
                     [](const Element &element) {
                       return !element.hidden && element.type == "animation" &&
                              !element.asset.empty();
                     });
}

bool runDisplay(const Options &options, std::string &error) {
  DisplayProfile profile;
  if (!resolveDisplayProfile(options, profile, error))
    return false;
  chineseFont.configure(defaultFontPath());
  Config config;
  {
    std::string configRaw;
    if (!loadConfig(options.config, config, configRaw, error, profile.width,
                    profile.height) ||
        configRaw.empty()) {
      if (error.empty())
        error = "OLED settings must be a JSON object";
      return false;
    }
  }
  StateSource source;
  if (!source.connect(error))
    return false;
  source.bindVariables(&config.variables);
  (void)source.claimName(error);
  while (!stopped.load() && !source.available()) {
    if (!source.process(error))
      return false;
    if (source.available())
      break;
    std::string ignored;
    (void)source.refresh(ignored);
    if (source.available())
      break;
    if (!source.waitUntil(Clock::now() + 1s, error))
      return false;
  }
  if (stopped.load())
    return true;
  Status status;
  source.take(status);
  IpRotation ipRotation;
  ipRotation.update(status, Clock::now());
  Device device(profile);
  if (!openDisplay(device, profile.device, profile.address, 5s, error))
    return false;
  LiveIndicator liveIndicator;
  liveIndicator.update(config.enabled && status.active && hasLiveLayer(config),
                       Clock::now());
  const std::filesystem::path animationRoot =
      std::getenv("ONEKVM_EXTENSION_DATA") != nullptr
          ? std::filesystem::path(std::getenv("ONEKVM_EXTENSION_DATA")) / "assets"
          : std::filesystem::path{};
  uint64_t animationTick = 0;
  std::unordered_map<std::string, CachedAnimation> animationCache;
  std::optional<OledAlert> currentAlert;
  auto alertDeadline = Clock::time_point::max();
  auto renderDisplayFrame = [&](const Config &source, const Status &current,
                                bool live, bool withAlert = true) {
    Config animated = source;
    updateAnimationLayers(animated, animationRoot, animationTick,
                          animationCache);
    animated.rotation = deviceRotation(profile, source.rotation);
    const OledAlert *alert =
        withAlert && currentAlert.has_value() ? &*currentAlert : nullptr;
    Status displayed = current;
    displayed.ip = ipRotation.current();
    return render(animated, displayed, live, profile.width, profile.height,
                  alert);
  };
  Canvas frame = renderDisplayFrame(config, status, liveIndicator.on());
  bool awake = config.enabled;
  std::optional<Canvas> displayedFrame;
  if (awake) {
    if (!device.initialize(error) || !device.show(frame, error))
      return false;
    displayedFrame = frame;
  } else if (!device.off(error))
    return false;
  if (options.once)
    return true;

  Canvas lastFrame = frame;
  auto lastChange = Clock::now();
  auto nextAnimation =
      (config.enabled && hasAnimationLayers(config)) ? Clock::now() + 33ms
                                                     : Clock::time_point::max();
  auto nextShift = Clock::now() + options.shiftInterval;
  const char *extensionData = std::getenv("ONEKVM_EXTENSION_DATA");
  const char *extensionSocket = std::getenv("ONEKVM_EXTENSION_SOCKET");
  const std::filesystem::path requestPath = extensionSocket != nullptr && extensionData != nullptr
      ? std::filesystem::path(extensionSocket) / ".play.request"
      : std::filesystem::path{};
  source.setWakeFd(options.playbackWake);
  int shiftIndex = 0;
  static constexpr std::array<std::pair<int, int>, 4> shifts = {
      {{0, 0}, {1, 0}, {1, 1}, {0, 1}}};
  using LiveFrameCache = std::array<std::array<Canvas, 2>, 4>;
  std::optional<LiveFrameCache> liveFrames;
  auto refreshLiveFrames = [&]() {
    if (!config.enabled || !status.active || !hasLiveLayer(config)) {
      liveFrames.reset();
      return;
    }
    const Canvas off =
        renderDisplayFrame(config, status, false, false);
    const Canvas on =
        renderDisplayFrame(config, status, true, false);
    LiveFrameCache cache;
    for (std::size_t index = 0; index < shifts.size(); ++index) {
      cache[index][0] = off;
      cache[index][1] = on;
      cache[index][0].shift(shifts[index].first, shifts[index].second);
      cache[index][1].shift(shifts[index].first, shifts[index].second);
    }
    liveFrames = std::move(cache);
  };
  auto showVisible = [&](const Canvas &visible, bool activity = true) -> bool {
    if (displayedFrame.has_value() && *displayedFrame == visible)
      return true;
    if (displayedFrame.has_value()) {
      if (!device.showChanged(*displayedFrame, visible, error))
        return false;
    } else if (!device.show(visible, error)) {
      return false;
    }
    displayedFrame = visible;
    if (activity)
      lastChange = Clock::now();
    return true;
  };
  refreshLiveFrames();
  auto apply = [&](const Config &nextConfigValue, const Status &nextStatus,
                   bool settingsChanged, bool forceShow = false) -> bool {
    Canvas nextFrame = renderDisplayFrame(nextConfigValue, nextStatus,
                                          liveIndicator.on());
    const bool frameChanged = forceShow || !(nextFrame == lastFrame);
    const bool showing =
        nextConfigValue.enabled || currentAlert.has_value();
    if (!showing) {
      if (awake && !device.off(error))
        return false;
      awake = false;
      displayedFrame.reset();
      shiftIndex = 0;
      config = nextConfigValue;
      status = nextStatus;
      lastFrame = nextFrame;
      liveFrames.reset();
      nextAnimation = Clock::time_point::max();
      return true;
    }
    if (settingsChanged || frameChanged) {
      if (!awake) {
        if (!device.initialize(error))
          return false;
        displayedFrame = Canvas(profile.width, profile.height);
      }
      if (!nextConfigValue.burnInProtection)
        shiftIndex = 0;
      const int dx = shifts[static_cast<std::size_t>(shiftIndex)].first;
      const int dy = shifts[static_cast<std::size_t>(shiftIndex)].second;
      if (dx == 0 && dy == 0) {
        if (!showVisible(nextFrame))
          return false;
      } else {
        Canvas visible = nextFrame;
        visible.shift(dx, dy);
        if (!showVisible(visible))
          return false;
      }
      awake = true;
    }
    config = nextConfigValue;
    status = nextStatus;
    lastFrame = nextFrame;
    if (!config.enabled || !status.active || !hasLiveLayer(config))
      liveFrames.reset();
    else if (settingsChanged || !liveFrames.has_value() ||
             (frameChanged && !hasAnimationLayers(config)))
      refreshLiveFrames();
    if (hasAnimationLayers(config) &&
        (config.enabled || currentAlert.has_value())) {
      if (nextAnimation == Clock::time_point::max())
        nextAnimation = Clock::now();
    } else {
      nextAnimation = Clock::time_point::max();
    }
    return true;
  };
  auto beginAlert = [&](OledAlert alert) -> bool {
    std::cerr << "onekvm-nanokvm-oled: show screen alert " << alert.id << '\n';
    currentAlert = std::move(alert);
    if (currentAlert->ttl_ms == 0)
      alertDeadline = Clock::time_point::max();
    else
      alertDeadline = Clock::now() +
                      std::chrono::milliseconds(currentAlert->ttl_ms);
    return apply(config, status, true, true);
  };
  auto endAlert = [&]() -> bool {
    currentAlert.reset();
    alertDeadline = Clock::time_point::max();
    return apply(config, status, true, true);
  };
  auto playRequested = [&]() -> bool {
    if (requestPath.empty())
      return true;
    std::string requested;
    if (!readPlaybackRequest(requestPath, requested))
      return true;
    const auto assetPath =
        std::filesystem::path(extensionData) / "assets" / requested;
    if (!std::filesystem::exists(assetPath))
      return true;
    if (!config.enabled && !device.initialize(error))
      return false;
    if (!playAsset(assetPath, device, profile,
                   deviceRotation(profile, config.rotation), error))
      return false;
    if (config.enabled) {
      if (!awake) {
        awake = true;
        displayedFrame = Canvas(profile.width, profile.height);
      }
      return showVisible(lastFrame);
    }
    return device.off(error);
  };
  auto consumeSource = [&]() -> bool {
    if (!source.process(error))
      return false;
    if (source.takeNameLost()) {
      std::string ignored;
      (void)source.claimName(ignored);
    }
    OledAlert nextAlert;
    if (source.takeAlert(nextAlert) && !beginAlert(std::move(nextAlert)))
      return false;
    std::string dismissedId;
    if (source.takeDismiss(dismissedId) && currentAlert.has_value() &&
        (dismissedId.empty() || dismissedId == currentAlert->id) &&
        !endAlert())
      return false;
    if (currentAlert.has_value() && Clock::now() >= alertDeadline &&
        !endAlert())
      return false;
    Status nextStatus;
    if (source.take(nextStatus)) {
      ipRotation.update(nextStatus, Clock::now());
      if (nextStatus.active != status.active)
        liveIndicator.update(false, Clock::now());
      /* Animation already redraws at 30 FPS. Do not let status updates
       * serialize another full frame unless the session itself changed. */
      if (!hasAnimationLayers(config) ||
          nextStatus.active != status.active) {
        if (!apply(config, nextStatus, false))
          return false;
      } else {
        status = nextStatus;
      }
    }
    if (source.takeVariablesChanged() && !apply(config, status, true))
      return false;
    return !source.takeWake() || playRequested();
  };

  while (!stopped.load()) {
    if (!consumeSource())
      return false;
    const auto now = Clock::now();
    const bool rotateIp = awake && config.enabled &&
        !currentAlert.has_value() &&
        std::any_of(config.layout.elements.begin(), config.layout.elements.end(),
                    [](const Element &element) {
                      return !element.hidden && element.type == "text" &&
                             element.text.find("{ip}") != std::string::npos;
                    });
    if (rotateIp && now >= ipRotation.deadline()) {
      ipRotation.advance(now);
      const auto previousChange = lastChange;
      if (!apply(config, status, false))
        return false;
      // Cycling addresses is not activity and must not postpone screen-off.
      lastChange = previousChange;
    }
    if (liveIndicator.update(awake && config.enabled && status.active &&
                                 !currentAlert.has_value() && hasLiveLayer(config),
                             now)) {
      if (liveFrames.has_value() && !currentAlert.has_value() &&
          !hasAnimationLayers(config)) {
        const std::size_t phase = liveIndicator.on() ? 1U : 0U;
        if (!showVisible((*liveFrames)[static_cast<std::size_t>(shiftIndex)]
                                     [phase]))
          return false;
        lastFrame = (*liveFrames)[0][phase];
      } else if (!apply(config, status, false)) {
        return false;
      }
    }
    bool pacedAnimation = false;
    if (now >= nextAnimation) {
      /* Overlay is painted inside render(). Keep 33 ms only while an
       * animation layer is visible; identical canvases must not write. */
      pacedAnimation = true;
      animationTick++;
      const auto frameStart = monotonicNow();
      if (!apply(config, status, false))
        return false;
      constexpr auto kAnimationPeriod = 33ms;
      while (monotonicNow() - frameStart < kAnimationPeriod) {
        const auto elapsed = monotonicNow() - frameStart;
        const int remainMs = static_cast<int>(std::chrono::duration_cast<
            std::chrono::milliseconds>(kAnimationPeriod - elapsed)
                                                  .count());
        if (remainMs <= 0)
          break;
        if (!source.waitRelativeMs(remainMs, error) || !consumeSource())
          return false;
      }
      nextAnimation = Clock::now();
    }
    if (!currentAlert.has_value() && awake && config.enabled &&
        config.burnInProtection && now >= nextShift) {
      shiftIndex = (shiftIndex + 1) % 4;
      Canvas visible = liveFrames.has_value()
                           ? (*liveFrames)[static_cast<std::size_t>(shiftIndex)]
                                          [liveIndicator.on() ? 1U : 0U]
                           : lastFrame;
      if (!liveFrames.has_value())
        visible.shift(shifts[static_cast<std::size_t>(shiftIndex)].first,
                      shifts[static_cast<std::size_t>(shiftIndex)].second);
      // Burn-in movement is not content activity and must not postpone sleep.
      if (!showVisible(visible, false))
        return false;
      nextShift = now + options.shiftInterval;
    }
    /* A live HDMI session is not idle. Sleep until the saved deadline
     * instead of polling once a second. */
    if (awake && config.sleepSeconds > 0 && !currentAlert.has_value() &&
        !status.active &&
        now - lastChange >= std::chrono::seconds(config.sleepSeconds)) {
      if (!device.off(error))
        return false;
      awake = false;
      displayedFrame.reset();
      nextShift = Clock::now() + options.shiftInterval;
    }
    auto nextSleep = Clock::time_point::max();
    if (awake && config.sleepSeconds > 0 && !currentAlert.has_value() &&
        !status.active)
      nextSleep = lastChange + std::chrono::seconds(config.sleepSeconds);
    auto nextShiftWake = Clock::time_point::max();
    if (!currentAlert.has_value() && awake && config.enabled &&
        config.burnInProtection)
      nextShiftWake = nextShift;
    const auto nextWake =
        std::min({nextShiftWake, nextSleep, nextAnimation, alertDeadline,
                  liveIndicator.deadline(),
                  rotateIp ? ipRotation.deadline() : Clock::time_point::max()});
    if (!pacedAnimation && !source.waitUntil(nextWake, error))
      return false;
  }
  /* C906L owns the panel. Leaving the last frame avoids 0xAE on restart. */
  if (device.usesRtos())
    return true;
  return !awake || device.off(error);
}

int applicationMain(int argc, char **argv) {
  /* 30 FPS animation cannot run at nice 19 under HDMI encode load. */
  (void)::setpriority(PRIO_PROCESS, 0, 5);
  Options options;
  std::string error;
  if (!parseOptions(argc, argv, options, error)) {
    std::cerr << "onekvm-nanokvm-oled: " << error << '\n';
    return 2;
  }
  if (options.controller) {
    const std::string input(std::istreambuf_iterator<char>(std::cin),
                            std::istreambuf_iterator<char>());
    std::string output;
    if (!controllerPlan(input, output, error)) {
      std::cerr << "onekvm-nanokvm-oled: " << error << '\n';
      return 1;
    }
    std::cout << output << '\n';
    return 0;
  }
  struct sigaction action{};
  action.sa_handler = stopSignal;
  sigemptyset(&action.sa_mask);
  sigaction(SIGINT, &action, nullptr);
  sigaction(SIGTERM, &action, nullptr);
  bool success = false;
  if (options.health)
    success = runHealth(options, error);
  else if (options.assetsServer) {
    const char *socket = std::getenv("ONEKVM_EXTENSION_SOCKET");
    const char *data = std::getenv("ONEKVM_EXTENSION_DATA");
    success = socket != nullptr && data != nullptr && runAssetServer(
        std::string(socket) + "/assets.sock", std::string(data) + "/assets", error);
  } else if (options.off) {
    DisplayProfile profile;
    success = resolveDisplayProfile(options, profile, error);
    if (success) {
      Device device(profile);
      success = openDisplay(device, profile.device, profile.address, 5s,
                            error) &&
                device.off(error);
    }
  } else {
    options.playbackWake = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (options.playbackWake < 0) {
      error = std::string("eventfd: ") + std::strerror(errno);
    } else {
      const char *socket = std::getenv("ONEKVM_EXTENSION_SOCKET");
      const char *data = std::getenv("ONEKVM_EXTENSION_DATA");
      if (socket != nullptr && data != nullptr) {
        std::thread([socketPath = std::string(socket),
                     dataPath = std::string(data),
                     wake = options.playbackWake] {
          std::string ignored;
          (void)runAssetServer(socketPath + "/assets.sock",
                               dataPath + "/assets", ignored, wake);
        }).detach();
      }
      success = runDisplay(options, error);
    }
  }
  if (!success) {
    std::cerr << "onekvm-nanokvm-oled: " << error << '\n';
    return 1;
  }
  return 0;
}

} // namespace onekvm::oled
