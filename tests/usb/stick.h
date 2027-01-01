#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace usb_test {
  using bytes_t = std::vector<std::uint8_t>;

  constexpr std::size_t HEAD = 48;
  constexpr std::size_t ASK = 40;
  constexpr std::size_t TELL = 320;
  constexpr std::uint32_t BLOCK = 512;
  constexpr std::int32_t STALLED = -32;
  constexpr std::int32_t TAKEN_BACK = -104;

  inline std::uint32_t big32(const std::uint8_t *from) {
    return std::uint32_t(from[0]) << 24 | std::uint32_t(from[1]) << 16 | std::uint32_t(from[2]) << 8 | from[3];
  }

  inline std::uint32_t big16(const std::uint8_t *from) {
    return std::uint32_t(from[0]) << 8 | from[1];
  }

  inline std::uint32_t little32(const std::uint8_t *from) {
    return std::uint32_t(from[3]) << 24 | std::uint32_t(from[2]) << 16 | std::uint32_t(from[1]) << 8 | from[0];
  }

  inline void put_big32(std::uint8_t *to, std::uint32_t value) {
    for (int at = 0; at < 4; ++at) {
      to[at] = static_cast<std::uint8_t>(value >> (24 - 8 * at));
    }
  }

  inline void put_big16(std::uint8_t *to, std::uint32_t value) {
    to[0] = static_cast<std::uint8_t>(value >> 8);
    to[1] = static_cast<std::uint8_t>(value);
  }

  inline void put_little32(std::uint8_t *to, std::uint32_t value) {
    for (int at = 0; at < 4; ++at) {
      to[at] = static_cast<std::uint8_t>(value >> (8 * at));
    }
  }

  inline void raise_to(std::atomic<std::uint32_t> &most, std::uint32_t value) {
    auto now = most.load();
    while (now < value && !most.compare_exchange_weak(now, value)) {
    }
  }

  class gadget_t {
  public:
    using say_t = std::function<void(bytes_t)>;

    virtual ~gadget_t() = default;

    void listen(say_t to) {
      say = std::move(to);
      pending.clear();
      imported = false;
      broken = false;
      reset();
    }

    void feed(const std::uint8_t *data, std::size_t size) {
      pending.insert(pending.end(), data, data + size);
      std::size_t at = 0;
      while (!broken) {
        auto used = take(pending.data() + at, pending.size() - at);
        if (!used) {
          break;
        }
        at += used;
      }
      pending.erase(pending.begin(), pending.begin() + static_cast<std::ptrdiff_t>(at));
    }

    bool is_broken() const {
      return broken;
    }

    std::atomic<std::uint32_t> largest_packet {0};
    std::atomic<std::uint32_t> configured {0};

  protected:
    struct packet_t {
      std::uint32_t number = 0;
      bool in = false;
      std::uint8_t endpoint = 0;
      std::uint32_t length = 0;
      const std::uint8_t *setup = nullptr;
      const std::uint8_t *data = nullptr;
    };

    virtual const bytes_t &device() const = 0;
    virtual const bytes_t &config() const = 0;
    virtual std::string text(int number) const = 0;
    virtual void reset() = 0;
    virtual void bulk(const packet_t &packet) = 0;
    virtual bool take_back(std::uint32_t number) = 0;

    virtual std::uint32_t speed() const {
      return 3;
    }

    virtual bytes_t capabilities() const {
      return {};
    }

    virtual bool special(const std::uint8_t *, bytes_t &) {
      return false;
    }

    virtual void after_control() {
    }

    void answer(std::uint32_t number, std::int32_t status, const std::uint8_t *data, std::uint32_t size, bool in) const {
      bytes_t all(HEAD);
      put_big32(&all[0], 3);
      put_big32(&all[4], number);
      put_big32(&all[20], static_cast<std::uint32_t>(status));
      put_big32(&all[24], size);
      if (in && size > 0) {
        all.insert(all.end(), data, data + size);
      }
      say(std::move(all));
    }

  private:
    std::size_t take(const std::uint8_t *from, std::size_t size) {
      if (!imported) {
        if (size < ASK) {
          return 0;
        }
        if (big32(from) != 0x01118003) {
          broken = true;
          return 0;
        }
        imported = true;
        import(std::string(reinterpret_cast<const char *>(from + 8), strnlen(reinterpret_cast<const char *>(from + 8), 32)));
        return ASK;
      }
      if (size < HEAD) {
        return 0;
      }
      auto kind = big32(from);
      packet_t packet;
      packet.number = big32(from + 4);
      if (kind == 2) {
        bytes_t all(HEAD);
        put_big32(&all[0], 4);
        put_big32(&all[4], packet.number);
        put_big32(&all[20], static_cast<std::uint32_t>(take_back(big32(from + 20)) ? TAKEN_BACK : 0));
        say(std::move(all));
        return HEAD;
      }
      packet.in = big32(from + 12) == 1;
      packet.endpoint = static_cast<std::uint8_t>(big32(from + 16));
      packet.length = big32(from + 24);
      packet.setup = from + 40;
      packet.data = from + HEAD;
      if (kind != 1 || packet.endpoint > 15 || packet.length > (64U << 20)) {
        broken = true;
        return 0;
      }
      auto whole = HEAD + (packet.in ? 0 : packet.length);
      if (size < whole) {
        return 0;
      }
      raise_to(largest_packet, packet.length);
      if (packet.endpoint) {
        bulk(packet);
      } else {
        control(packet);
      }
      return whole;
    }

    void import(const std::string &busid) const {
      bytes_t all(TELL);
      put_big32(&all[0], 0x01110003);
      std::string path = "/sys/devices/software/" + busid;
      std::ranges::copy(path, all.begin() + 8);
      std::ranges::copy(busid, all.begin() + 264);
      put_big32(&all[296], 1);
      put_big32(&all[300], 2);
      put_big32(&all[304], speed());
      put_big16(&all[308], device()[8] | device()[9] << 8);
      put_big16(&all[310], device()[10] | device()[11] << 8);
      put_big16(&all[312], device()[12] | device()[13] << 8);
      all[317] = 1;
      all[318] = 1;
      all[319] = 1;
      say(std::move(all));
    }

    bytes_t string_block(int number) const {
      if (number == 0) {
        return {4, 3, 0x09, 0x04};
      }
      auto words = text(number);
      if (words.empty()) {
        return {};
      }
      bytes_t all {static_cast<std::uint8_t>(2 + 2 * words.size()), 3};
      for (char letter : words) {
        all.push_back(static_cast<std::uint8_t>(letter));
        all.push_back(0);
      }
      return all;
    }

    void control(const packet_t &packet) {
      const auto *setup = packet.setup;
      bytes_t reply;
      bool good = true;
      if (special(setup, reply)) {
      } else if (setup[0] == 0x80 && setup[1] == 6) {
        switch (setup[3]) {
          case 1:
            reply = device();
            break;
          case 2:
            reply = config();
            break;
          case 3:
            reply = string_block(setup[2]);
            break;
          case 15:
            reply = capabilities();
            break;
          default:
            break;
        }
        good = !reply.empty();
      } else if (setup[0] == 0x80 && setup[1] == 8) {
        reply = {1};
      } else if ((setup[0] & 0x80) && setup[1] == 0) {
        reply = {0, 0};
      } else if (setup[0] == 0x00 && setup[1] == 9) {
        ++configured;
        reset();
      } else if (setup[1] != 11 && setup[1] != 1 && setup[1] != 3 && setup[1] != 0x30 && setup[1] != 0x31) {
        good = false;
      }
      reply.resize(std::min<std::size_t>(reply.size(), packet.length));
      answer(packet.number, good ? 0 : STALLED, reply.data(), packet.in ? static_cast<std::uint32_t>(reply.size()) : packet.length, packet.in);
      after_control();
    }

    say_t say;
    bytes_t pending;
    bool imported = false;
    bool broken = false;
  };

  struct disk_t {
    disk_t(std::string serial, std::size_t size):
        serial(std::move(serial)),
        data(size) {
    }

    const std::string serial;
    bytes_t data;
    std::atomic<std::uint64_t> written {0};
    std::atomic<std::uint64_t> orders {0};
    std::atomic<std::uint64_t> flushes {0};
    std::atomic<std::uint32_t> largest_read {0};
    std::atomic<std::uint32_t> largest_write {0};
  };

  class stick_t: public gadget_t {
  public:
    explicit stick_t(std::shared_ptr<disk_t> disk, bool fast = false):
        disk(std::move(disk)),
        fast(fast) {
    }

  private:
    enum class state_e {
      ready,
      data_in,
      data_out,
      status
    };

    const bytes_t &device() const override {
      static const bytes_t block {18, 1, 0x00, 0x02, 0, 0, 0, 64, 0x09, 0x12, 0x01, 0x00, 0x00, 0x01, 1, 2, 3, 1};
      static const bytes_t quick {18, 1, 0x00, 0x03, 0, 0, 0, 9, 0x09, 0x12, 0x01, 0x00, 0x00, 0x01, 1, 2, 3, 1};
      return fast ? quick : block;
    }

    std::uint32_t speed() const override {
      return fast ? 5 : 3;
    }

    bytes_t capabilities() const override {
      return fast ? bytes_t {5, 15, 22, 0, 2, 7, 16, 2, 2, 0, 0, 0, 10, 16, 3, 0, 0x0e, 0, 1, 10, 0xff, 0x07} : bytes_t {};
    }

    const bytes_t &config() const override {
      static const bytes_t block {9, 2, 32, 0, 1, 1, 0, 0x80, 50, 9, 4, 0, 0, 2, 8, 6, 0x50, 0, 7, 5, 0x81, 2, 0x00, 0x02, 0, 7, 5, 0x02, 2, 0x00, 0x02, 0};
      static const bytes_t quick {9, 2, 44, 0, 1, 1, 0, 0x80, 50, 9, 4, 0, 0, 2, 8, 6, 0x50, 0, 7, 5, 0x81, 2, 0x00, 0x04, 0, 6, 48, 15, 0, 0, 0, 7, 5, 0x02, 2, 0x00, 0x04, 0, 6, 48, 15, 0, 0, 0};
      return fast ? quick : block;
    }

    std::string text(int number) const override {
      return number == 1 ? "Test" : number == 2 ? "Software Stick" : number == 3 ? disk->serial : "";
    }

    void reset() override {
      state = state_e::ready;
      stalled_in = stalled_out = false;
      reply.clear();
      reads.clear();
    }

    bool special(const std::uint8_t *setup, bytes_t &told) override {
      if (setup[0] == 0xa1 && setup[1] == 0xfe) {
        told = {0};
        return true;
      }
      if (setup[0] == 0x21 && setup[1] == 0xff) {
        state = state_e::ready;
        stalled_in = stalled_out = false;
        reply.clear();
        return true;
      }
      if (setup[0] == 0x02 && setup[1] == 1) {
        (setup[4] & 0x80 ? stalled_in : stalled_out) = false;
        return true;
      }
      return false;
    }

    void after_control() override {
      pump();
    }

    bool take_back(std::uint32_t number) override {
      return std::erase_if(reads, [number](const packet_t &one) {
               return one.number == number;
             }) > 0;
    }

    void bulk(const packet_t &packet) override {
      if (packet.in) {
        reads.push_back(packet);
      } else {
        write(packet);
      }
      pump();
    }

    void write(const packet_t &packet) {
      if (stalled_out) {
        answer(packet.number, STALLED, nullptr, 0, false);
        return;
      }
      if (state == state_e::data_out) {
        auto part = std::min(packet.length, left);
        if (to) {
          std::memcpy(to, packet.data, part);
          to += part;
          disk->written += part;
        }
        left -= part;
        if (left == 0) {
          state = state_e::status;
        }
      } else if (packet.length == 31 && little32(packet.data) == 0x43425355) {
        order(packet.data);
      } else {
        stalled_in = stalled_out = true;
        answer(packet.number, STALLED, nullptr, 0, false);
        return;
      }
      answer(packet.number, 0, nullptr, packet.length, false);
    }

    void fail(std::uint8_t why, std::uint8_t detail) {
      failed = true;
      sense = why;
      code = detail;
    }

    void order(const std::uint8_t *block) {
      std::memcpy(tag, block + 4, 4);
      expected = little32(block + 8);
      bool in = block[12] & 0x80;
      const auto *scsi = block + 15;
      auto first = big32(scsi + 2);
      auto count = big16(scsi + 7);
      auto blocks = static_cast<std::uint32_t>(disk->data.size() / BLOCK);
      bool stall = false;
      failed = false;
      reply.clear();
      from = nullptr;
      to = nullptr;
      left = 0;
      sent = 0;
      ++disk->orders;

      switch (scsi[0]) {
        case 0x35:
          ++disk->flushes;
          break;
        case 0x00:
        case 0x1b:
        case 0x1e:
        case 0x2f:
          break;
        case 0x03:
          reply.assign(18, 0);
          reply[0] = 0x70;
          reply[2] = sense;
          reply[7] = 10;
          reply[12] = code;
          sense = code = 0;
          break;
        case 0x12:
          if (scsi[1] & 1) {
            fail(5, 0x24);
            stall = true;
            break;
          }
          reply.assign(36, ' ');
          reply[0] = 0;
          reply[1] = 0x80;
          reply[2] = 4;
          reply[3] = 2;
          reply[4] = 31;
          reply[5] = reply[6] = reply[7] = 0;
          std::memcpy(&reply[8], "Test    Software Stick  1.00", 28);
          break;
        case 0x1a:
          reply = {3, 0, 0, 0};
          break;
        case 0x25:
          reply.resize(8);
          put_big32(&reply[0], blocks - 1);
          put_big32(&reply[4], BLOCK);
          break;
        case 0x28:
        case 0x2a:
          if (std::uint64_t(first) + count > blocks || count * BLOCK < expected) {
            fail(5, 0x21);
            stall = in;
          } else if (scsi[0] == 0x28) {
            from = disk->data.data() + std::uint64_t(first) * BLOCK;
            left = count * BLOCK;
            raise_to(disk->largest_read, left);
          } else {
            to = disk->data.data() + std::uint64_t(first) * BLOCK;
            raise_to(disk->largest_write, count * BLOCK);
          }
          break;
        default:
          fail(5, 0x20);
          stall = true;
      }

      if (expected == 0) {
        state = state_e::status;
      } else if (in) {
        if (!from) {
          from = reply.data();
          left = static_cast<std::uint32_t>(reply.size());
        }
        left = std::min(left, expected);
        state = stall ? state_e::status : state_e::data_in;
        stalled_in = stall;
      } else {
        left = expected;
        state = state_e::data_out;
      }
    }

    void pump() {
      while (!reads.empty()) {
        auto one = reads.front();
        if (stalled_in) {
          reads.pop_front();
          answer(one.number, STALLED, nullptr, 0, true);
        } else if (state == state_e::data_in) {
          auto part = std::min(one.length, left);
          reads.pop_front();
          answer(one.number, 0, from, part, true);
          from += part;
          left -= part;
          sent += part;
          if (part < one.length || sent == expected) {
            state = state_e::status;
          }
        } else if (state == state_e::status) {
          std::uint8_t status[13] {'U', 'S', 'B', 'S', tag[0], tag[1], tag[2], tag[3]};
          put_little32(status + 8, to ? 0 : expected - std::min(expected, sent));
          status[12] = failed;
          reads.pop_front();
          state = state_e::ready;
          answer(one.number, 0, status, std::min<std::uint32_t>(one.length, 13), true);
        } else {
          return;
        }
      }
    }

    std::shared_ptr<disk_t> disk;
    const bool fast;
    std::deque<packet_t> reads;
    state_e state = state_e::ready;
    bool stalled_in = false;
    bool stalled_out = false;
    bool failed = false;
    std::uint8_t sense = 0;
    std::uint8_t code = 0;
    std::uint8_t tag[4] {};
    std::uint32_t expected = 0;
    std::uint32_t left = 0;
    std::uint32_t sent = 0;
    const std::uint8_t *from = nullptr;
    std::uint8_t *to = nullptr;
    bytes_t reply;
  };

  class phone_t: public gadget_t {
  public:
    explicit phone_t(std::string serial):
        serial(std::move(serial)) {
    }

    std::atomic<std::uint32_t> questions {0};

  private:
    const bytes_t &device() const override {
      static const bytes_t block {18, 1, 0x00, 0x02, 0, 0, 0, 64, 0x09, 0x12, 0x02, 0x00, 0x00, 0x01, 1, 2, 3, 1};
      return block;
    }

    const bytes_t &config() const override {
      static const bytes_t block {9, 2, 39, 0, 1, 1, 0, 0x80, 50, 9, 4, 0, 0, 3, 6, 1, 1, 0, 7, 5, 0x81, 2, 0x00, 0x02, 0, 7, 5, 0x02, 2, 0x00, 0x02, 0, 7, 5, 0x83, 3, 28, 0, 6};
      return block;
    }

    std::string text(int number) const override {
      return number == 1 ? "Test" : number == 2 ? "Software Phone" : number == 3 ? serial : "";
    }

    void reset() override {
      reads.clear();
      answers.clear();
    }

    bool take_back(std::uint32_t number) override {
      return std::erase_if(reads, [number](const packet_t &one) {
               return one.number == number;
             }) > 0;
    }

    static void add16(bytes_t &all, std::uint32_t value) {
      all.push_back(static_cast<std::uint8_t>(value));
      all.push_back(static_cast<std::uint8_t>(value >> 8));
    }

    static void add32(bytes_t &all, std::uint32_t value) {
      add16(all, value & 0xffff);
      add16(all, value >> 16);
    }

    static void add_list(bytes_t &all, const std::vector<std::uint32_t> &values) {
      add32(all, static_cast<std::uint32_t>(values.size()));
      for (auto value : values) {
        add16(all, value);
      }
    }

    static void add_text(bytes_t &all, const std::string &words) {
      all.push_back(static_cast<std::uint8_t>(words.size() + 1));
      for (char letter : words) {
        add16(all, static_cast<std::uint8_t>(letter));
      }
      add16(all, 0);
    }

    bytes_t about() const {
      bytes_t all;
      add16(all, 100);
      add32(all, 6);
      add16(all, 100);
      add_text(all, "microsoft.com: 1.0;");
      add16(all, 0);
      add_list(all, {0x1001, 0x1002, 0x1003, 0x1004, 0x1005, 0x1007});
      add_list(all, {});
      add_list(all, {});
      add_list(all, {});
      add_list(all, {0x3000, 0x3001});
      add_text(all, "Test");
      add_text(all, "Software Phone");
      add_text(all, "1.0");
      add_text(all, serial);
      return all;
    }

    void queue(std::uint32_t kind, std::uint32_t code, const std::uint8_t *number, const bytes_t &data = {}) {
      bytes_t all;
      add32(all, static_cast<std::uint32_t>(12 + data.size()));
      add16(all, kind);
      add16(all, code);
      all.insert(all.end(), number, number + 4);
      all.insert(all.end(), data.begin(), data.end());
      answers.push_back(std::move(all));
    }

    void bulk(const packet_t &packet) override {
      if (packet.in) {
        reads.push_back(packet);
      } else {
        if (packet.length >= 12 && packet.data[4] == 1) {
          auto code = std::uint32_t(packet.data[6]) | std::uint32_t(packet.data[7]) << 8;
          bool known = code >= 0x1001 && code <= 0x1004;
          if (code == 0x1001) {
            queue(2, code, packet.data + 8, about());
          } else if (code == 0x1004) {
            queue(2, code, packet.data + 8, bytes_t(4));
          }
          queue(3, known ? 0x2001 : 0x2005, packet.data + 8);
          ++questions;
        }
        answer(packet.number, 0, nullptr, packet.length, false);
      }
      for (auto one = std::ranges::find(reads, 1, &packet_t::endpoint); one != reads.end() && !answers.empty(); one = std::ranges::find(reads, 1, &packet_t::endpoint)) {
        auto &told = answers.front();
        auto asked = *one;
        auto part = std::min<std::uint32_t>(asked.length, static_cast<std::uint32_t>(told.size()));
        reads.erase(one);
        answer(asked.number, 0, told.data(), part, true);
        told.erase(told.begin(), told.begin() + part);
        if (told.empty()) {
          answers.pop_front();
        }
      }
    }

    std::string serial;
    std::deque<packet_t> reads;
    std::deque<bytes_t> answers;
  };
}
