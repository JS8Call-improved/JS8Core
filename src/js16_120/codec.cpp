#include "js8core/js16_120/codec.hpp"
#include "js8core/js16_120/wire.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <fstream>
#include <regex>
#include <sstream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "js16_120/detail/bigint.hpp"
#include "js16_120/detail/interval.hpp"

namespace js8core::js16_120 {
namespace {

using detail::U256;

constexpr char kAlphabet[] =
    " ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.,?!'/-+():;@&=%#*$[]<>_\"";
constexpr std::size_t kAlphabetSize = 62;
constexpr char kLetters[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ";
constexpr char kDigits[] = "0123456789";
// The wire revision identifies one frozen probability model.
constexpr std::size_t kModelBytes = 6836718;
constexpr std::uint32_t kModelCrc = 0x65905643;

// Radio abbreviations, operating terms, and conversational words.
constexpr char kRadioTerms[] =
    "CQ DE K KN DX PSE AGN QRZ QSL QSO QTH QSB QRM QRN QRP QRT QRV QRX QSY "
    "QRO QRL QRG QRS QSP QTC RST SNR DB RPT SIG CPY TU TNX TKS 73 88 BK SK "
    "RR RRR RR73 FB OM ES GD GM GA GE GN GL BTU HI 5NN 599 579 559 "
    "CW SSB USB LSB FM AM JS8 FT8 BAND 10M 15M 20M 30M 40M 80M 160M "
    "ANT ANTENNA DIPOLE WIRE YAGI VERTICAL TUNER FEEDLINE POWER WATTS BATTERY "
    "RIG RADIO AUDIO SIGNAL REPORT STATION CONTACT NAME GRID UTC KHZ MHZ "
    "RELAY NET TRAFFIC MSG ACK TEST CALL LISTENING PORTABLE WX TEMP WIND RAIN "
    "THE AND YOU YOUR FROM WITH HERE GOOD COPY THANKS PLEASE BACK OVER";

using Prob = std::array<std::int64_t, kAlphabetSize>;

int alphabet_index(char c) {
  for (int i = 0; i < static_cast<int>(kAlphabetSize); ++i) {
    if (kAlphabet[i] == c) return i;
  }
  return -1;
}

bool is_upper(char c) { return c >= 'A' && c <= 'Z'; }
bool is_lower(char c) { return c >= 'a' && c <= 'z'; }
bool is_digit(char c) { return c >= '0' && c <= '9'; }

char upper_ascii(char c) {
  return is_lower(c) ? static_cast<char>(c - 'a' + 'A') : c;
}

// Code letter identity with the shared language model, then select its case
// inside that interval. A run of capitals (typical on air) costs almost
// nothing, but mixed-case text can use the same predictors instead of escapes.
struct LetterCase {
  std::array<std::uint32_t, 3> cdf() const {
    if (upper_run >= 2) return {0, 255, 256};
    if (seen_lower) return {0, upper_run == 0 ? 12u : 64u, 256};
    return {0, 224, 256};
  }

  void observe(bool lower) {
    if (lower) {
      seen_lower = true;
      upper_run = 0;
    } else if (upper_run < 2) {
      ++upper_run;
    }
  }

  int upper_run = 0;
  bool seen_lower = false;
};

bool all_upper(std::string_view s) {
  if (s.empty()) return false;
  for (char c : s) {
    if (!is_upper(c)) return false;
  }
  return true;
}

bool match_alpha(std::string_view s, int lo, int hi) {
  if (static_cast<int>(s.size()) < lo || static_cast<int>(s.size()) > hi) {
    return false;
  }
  for (char c : s) {
    if (!is_upper(c)) return false;
  }
  return !s.empty();
}

// [A-Z]{1,2}[0-9][A-Z]{0,max_tail}
bool match_callsign(std::string_view s, int max_tail) {
  std::size_t i = 0;
  int lead = 0;
  while (i < s.size() && lead < 2 && is_upper(s[i])) {
    ++i;
    ++lead;
  }
  if (lead < 1 || i >= s.size() || !is_digit(s[i])) return false;
  ++i;
  int tail = 0;
  while (i < s.size() && tail < max_tail && is_upper(s[i])) {
    ++i;
    ++tail;
  }
  return i == s.size();
}

bool match_grid(std::string_view s) {  // [A-R]{2}[0-9]
  return s.size() == 3 && s[0] >= 'A' && s[0] <= 'R' && s[1] >= 'A' &&
         s[1] <= 'R' && is_digit(s[2]);
}

bool match_grid4(std::string_view s) {  // [A-R]{2}[0-9]{2}
  return s.size() == 4 && s[0] >= 'A' && s[0] <= 'R' && s[1] >= 'A' &&
         s[1] <= 'R' && is_digit(s[2]) && is_digit(s[3]);
}

bool match_number(std::string_view s) {  // [+-]?[0-9.]+
  std::size_t i = 0;
  if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
  if (i >= s.size()) return false;
  for (; i < s.size(); ++i) {
    if (!(is_digit(s[i]) || s[i] == '.')) return false;
  }
  return true;
}

bool valid_utf8(std::span<const std::uint8_t> s) {
  std::size_t i = 0;
  while (i < s.size()) {
    const std::uint8_t c = s[i];
    if (c < 0x80) {
      ++i;
      continue;
    }
    int length;
    std::uint32_t cp;
    if ((c & 0xE0) == 0xC0) {
      length = 2;
      cp = c & 0x1F;
    } else if ((c & 0xF0) == 0xE0) {
      length = 3;
      cp = c & 0x0F;
    } else if ((c & 0xF8) == 0xF0) {
      length = 4;
      cp = c & 0x07;
    } else {
      return false;
    }
    if (i + static_cast<std::size_t>(length) > s.size()) return false;
    for (int k = 1; k < length; ++k) {
      const std::uint8_t cc = s[i + static_cast<std::size_t>(k)];
      if ((cc & 0xC0) != 0x80) return false;
      cp = (cp << 6) | (cc & 0x3F);
    }
    if ((length == 2 && cp < 0x80) || (length == 3 && cp < 0x800) ||
        (length == 4 && cp < 0x10000) || cp > 0x10FFFF ||
        (cp >= 0xD800 && cp <= 0xDFFF)) {
      return false;
    }
    i += static_cast<std::size_t>(length);
  }
  return true;
}

struct SparseCounts {
  std::vector<std::pair<std::uint8_t, std::int64_t>> items;
  std::int64_t total = 0;

  void add(std::uint8_t symbol, std::int64_t value) {
    total += value;
    for (auto& item : items) {
      if (item.first == symbol) {
        item.second += value;
        return;
      }
    }
    items.emplace_back(symbol, value);
  }

  std::int64_t get(std::uint8_t symbol) const {
    for (const auto& item : items) {
      if (item.first == symbol) return item.second;
    }
    return 0;
  }
};

struct Dense256 {
  std::array<std::int64_t, 256> a{};
  std::int64_t total = 0;
};

void materialize(SparseCounts const& source, Dense256& out) {
  out.a.fill(0);
  out.total = source.total;
  for (const auto& item : source.items) out.a[item.first] = item.second;
}

Prob mix(Prob const& p, Dense256 const& d, std::int64_t x, std::int64_t y) {
  if (d.total <= 0) return p;
  Prob out;
  for (std::size_t i = 0; i < kAlphabetSize; ++i) {
    const std::uint8_t byte =
        static_cast<std::uint8_t>(static_cast<unsigned char>(kAlphabet[i]));
    const __int128 term =
        static_cast<__int128>(d.a[byte]) * 1000000 * x / d.total;
    const __int128 numerator = static_cast<__int128>(p[i]) * (y - x) + term;
    out[i] = static_cast<std::int64_t>(numerator / y);
  }
  return out;
}

Prob mix_sparse(Prob const& p, SparseCounts const& d, std::int64_t x,
                std::int64_t y) {
  Dense256 dense;
  materialize(d, dense);
  return mix(p, dense, x, y);
}

Prob mix_prob(Prob const& p, Prob const& counts, std::int64_t x,
              std::int64_t y) {
  Dense256 dense;
  dense.a.fill(0);
  for (std::size_t i = 0; i < kAlphabetSize; ++i) {
    const std::uint8_t byte =
        static_cast<std::uint8_t>(static_cast<unsigned char>(kAlphabet[i]));
    dense.a[byte] = counts[i];
    dense.total += counts[i];
  }
  return mix(p, dense, x, y);
}

struct Reader {
  std::span<const std::uint8_t> data;
  std::size_t pos = 0;

  void need(std::size_t n) const {
    if (pos + n > data.size()) throw std::runtime_error("JS16 120 model truncated");
  }
  std::uint8_t u8() {
    need(1);
    return data[pos++];
  }
  std::uint32_t u32() {
    need(4);
    std::uint32_t value = static_cast<std::uint32_t>(data[pos]) |
                          (static_cast<std::uint32_t>(data[pos + 1]) << 8) |
                          (static_cast<std::uint32_t>(data[pos + 2]) << 16) |
                          (static_cast<std::uint32_t>(data[pos + 3]) << 24);
    pos += 4;
    return value;
  }
  std::uint64_t u64() {
    need(8);
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i) {
      value |= static_cast<std::uint64_t>(data[pos + static_cast<std::size_t>(i)])
               << (8 * i);
    }
    pos += 8;
    return value;
  }
  std::string_view bytes(std::uint32_t n) {
    need(n);
    std::string_view view(reinterpret_cast<const char*>(data.data() + pos), n);
    pos += n;
    return view;
  }
};

void subdivide(U256 const& lo, U256 const& hi,
               std::span<const std::uint32_t> cum, int symbol, U256& out_lo,
               U256& out_hi) {
  U256 a;
  U256 b;
  detail::bounds(lo, hi, cum, symbol, a, b);
  out_lo = a;
  out_hi = b;
}

}  // namespace

struct Codec::Impl {
  std::string alphabet;
  std::int64_t lex_total = 0;
  std::vector<std::string> strings;
  std::unordered_map<std::string_view, SparseCounts> lex;
  std::unordered_map<std::string_view, SparseCounts> tail;
  std::unordered_map<std::string_view,
                     std::vector<std::pair<std::string_view, std::int64_t>>>
      pairs_by_a;
  std::unordered_map<std::string_view,
                     std::vector<std::pair<std::string_view, std::int64_t>>>
      conditional_weights;
  std::unordered_map<std::string_view, SparseCounts> ng;
  std::unordered_map<std::string, SparseCounts> radio_prefix;

  mutable std::unordered_map<std::string, std::array<std::uint32_t, 64>>
      cdf_cache;
  mutable std::unordered_map<std::string, std::pair<Prob, Prob>> experts_cache;
  mutable std::unordered_map<std::string, std::int64_t> odds_cache;
  mutable std::unordered_map<
      std::string, std::unordered_map<std::string, SparseCounts>>
      following_cache;
  mutable std::unordered_map<
      std::string, std::unordered_map<std::string, SparseCounts>>
      continuations_cache;

  void build_radio_prefix() {
    std::istringstream stream(kRadioTerms);
    std::string word;
    while (stream >> word) {
      for (std::size_t i = 0; i <= word.size(); ++i) {
        const char c = (i < word.size()) ? word[i] : ' ';
        radio_prefix[word.substr(0, i)].add(
            static_cast<std::uint8_t>(static_cast<unsigned char>(c)), 1);
      }
    }
  }

  std::unordered_map<std::string, SparseCounts> const& following(
      std::string const& a) const {
    const auto cached = following_cache.find(a);
    if (cached != following_cache.end()) return cached->second;

    std::unordered_map<std::string, SparseCounts> tree;
    const auto found =
        pairs_by_a.find(std::string_view(a.data(), a.size()));
    if (found != pairs_by_a.end()) {
      for (const auto& entry : found->second) {
        const std::string_view b = entry.first;
        const std::int64_t n = entry.second;
        for (std::size_t i = 0; i <= b.size(); ++i) {
          const char c = (i < b.size()) ? b[i] : ' ';
          tree[std::string(b.substr(0, i))].add(
              static_cast<std::uint8_t>(static_cast<unsigned char>(c)), n);
        }
      }
    }
    if (following_cache.size() >= 128) following_cache.clear();
    return following_cache.emplace(a, std::move(tree)).first->second;
  }

  std::unordered_map<std::string, SparseCounts> const& continuations(
      std::string const& key) const {
    const auto cached = continuations_cache.find(key);
    if (cached != continuations_cache.end()) return cached->second;

    std::unordered_map<std::string, SparseCounts> tree;
    const auto found = conditional_weights.find(key);
    if (found != conditional_weights.end()) {
      for (const auto& entry : found->second) {
        const std::string_view word = entry.first;
        const std::int64_t weight = entry.second;
        for (std::size_t i = 0; i <= word.size(); ++i) {
          const char c = (i < word.size()) ? word[i] : ' ';
          tree[std::string(word.substr(0, i))].add(
              static_cast<std::uint8_t>(static_cast<unsigned char>(c)), weight);
        }
      }
    }
    if (continuations_cache.size() >= 160) continuations_cache.clear();
    return continuations_cache.emplace(key, std::move(tree)).first->second;
  }

  Dense256 language(std::vector<std::string> const& history,
                    std::string_view w) const {
    Dense256 counts;
    const auto lex_entry = lex.find(w);
    if (lex_entry != lex.end() && lex_total > 0) {
      for (const auto& item : lex_entry->second.items) {
        const std::int64_t value =
            item.second * 1000000000 / lex_total;
        counts.a[item.first] = value;
        counts.total += value;
      }
    }

    for (int size = 1; size <= 2; ++size) {
      if (static_cast<int>(history.size()) < size) break;
      std::string key;
      for (std::size_t i = history.size() - static_cast<std::size_t>(size);
           i < history.size(); ++i) {
        if (!key.empty()) key += ' ';
        key += history[i];
      }
      const auto& tree = continuations(key);
      if (tree.empty()) continue;

      const auto found = tree.find(std::string(w));
      Dense256 d;
      if (found != tree.end()) materialize(found->second, d);
      const auto root = tree.find(std::string());
      const std::int64_t mass = (root != tree.end()) ? root->second.total : 0;
      const std::int64_t backoff = std::max<std::int64_t>(160000, 1000000 - mass);

      Dense256 next;
      for (std::size_t c = 0; c < 256; ++c) {
        const std::int64_t value =
            counts.a[c] * backoff / 1000000 + d.a[c] * 1000;
        next.a[c] = value;
        next.total += value;
      }
      counts = next;
    }

    if (!w.empty()) {
      const std::int64_t stop = counts.a[static_cast<std::size_t>(' ')];
      counts.a[static_cast<std::size_t>(' ')] = stop * 90 / 100;
      const char* punctuation = ".,?!";
      const int shares[] = {5, 3, 1, 1};
      for (int i = 0; i < 4; ++i) {
        counts.a[static_cast<std::size_t>(punctuation[i])] +=
            stop * shares[i] / 100;
      }
      counts.total = 0;
      for (std::size_t c = 0; c < 256; ++c) counts.total += counts.a[c];
    }
    return counts;
  }

  Prob radio(std::string_view ctx, Prob const& p) const {
    std::string_view token = ctx;
    const std::size_t last_space = ctx.rfind(' ');
    if (last_space != std::string_view::npos) token = ctx.substr(last_space + 1);

    std::string_view previous;
    {
      std::vector<std::string_view> parts;
      std::size_t start = 0;
      while (true) {
        const std::size_t space = ctx.find(' ', start);
        if (space == std::string_view::npos) {
          parts.push_back(ctx.substr(start));
          break;
        }
        parts.push_back(ctx.substr(start, space - start));
        start = space + 1;
      }
      if (parts.size() >= 2) previous = parts[parts.size() - 2];
    }

    Prob q = p;
    const auto prefix = radio_prefix.find(std::string(token));
    if (prefix != radio_prefix.end()) q = mix_sparse(q, prefix->second, 55, 100);

    auto blend = [&q](std::string_view chars, int percent) {
      Dense256 dense;
      for (char c : chars) {
        const std::uint8_t byte =
            static_cast<std::uint8_t>(static_cast<unsigned char>(c));
        dense.a[byte] += 1;
        dense.total += 1;
      }
      q = mix(q, dense, percent, 100);
    };

    if (token.empty()) {
      std::string chars = std::string(kLetters) + "KKNWWAV" + kDigits + "+-";
      blend(chars, 28);
      if (previous == "CQ") blend("CCCDDKWN", 65);
      if (previous == "DE") blend("KKKNNWWWAVFG", 65);
    } else if (match_alpha(token, 1, 2)) {
      const bool special = token == "K" || token == "N" || token == "W" ||
                           token == "VE" || token == "VA" || token == "G" ||
                           token == "F";
      if (special || prefix == radio_prefix.end()) {
        blend(kDigits, 43);
      } else {
        blend(kDigits, 9);
      }
    } else if (match_callsign(token, 3)) {
      const std::size_t first_digit = token.find_first_of(kDigits);
      const char digit_char = token[first_digit];
      const std::size_t last_digit = token.rfind(digit_char);
      const std::size_t suffix = token.size() - last_digit - 1;
      blend(kLetters, 90);
      if (match_grid(token)) blend(kDigits, 35);
      static const int shares[] = {0, 20, 36, 91};
      const int percent = shares[std::min<std::size_t>(suffix, 3)];
      blend(" /  ", percent);
    } else if (match_grid4(token)) {
      blend(" ", 75);
    } else if (match_number(token)) {
      std::string chars = std::string(kDigits) + "    .VMWZ/";
      blend(chars, 64);
    } else if (token == "+" || token == "-") {
      blend(kDigits, 92);
    } else if (!token.empty() && token.back() == '/') {
      blend("PMQ", 66);
    }
    return q;
  }

  std::pair<Prob, Prob> experts(std::string_view ctx) const {
    std::string key(ctx);
    const auto cached = experts_cache.find(key);
    if (cached != experts_cache.end()) return cached->second;

    std::string_view use = ctx;
    std::string trimmed(key);
    static const std::regex pattern(R"((?:^| )([A-Z']+ [A-Z']+ [A-Z']*)$)");
    std::smatch match;
    if (std::regex_search(trimmed, match, pattern) && match[1].length() >= 5) {
      use = std::string_view(trimmed).substr(
          static_cast<std::size_t>(match.position(1)),
          static_cast<std::size_t>(match.length(1)));
    }

    auto result = _experts(use, ctx.size() < 6);
    if (experts_cache.size() >= 6000) experts_cache.clear();
    experts_cache.emplace(key, result);
    return result;
  }

  std::pair<Prob, Prob> _experts(std::string_view ctx, bool near_start) const {
    Prob q = predict(ctx);

    std::size_t word_start = ctx.size();
    while (word_start > 0) {
      const char c = ctx[word_start - 1];
      if (is_upper(c) || c == '\'') {
        --word_start;
      } else {
        break;
      }
    }
    const std::string_view w = ctx.substr(word_start);
    const std::string_view prefix = ctx.substr(0, word_start);

    std::string trimmed(prefix);
    while (!trimmed.empty() && trimmed.back() == ' ') trimmed.pop_back();
    const std::size_t dot = trimmed.rfind('.');
    const std::string_view segment =
        (dot == std::string::npos)
            ? std::string_view(trimmed)
            : std::string_view(trimmed).substr(dot + 1);

    std::vector<std::string> words;
    {
      std::size_t i = 0;
      while (i < segment.size()) {
        const char c = segment[i];
        if (is_upper(c) || c == '\'') {
          const std::size_t start = i;
          while (i < segment.size() &&
                 (is_upper(segment[i]) || segment[i] == '\'')) {
            ++i;
          }
          words.emplace_back(segment.substr(start, i - start));
        } else {
          ++i;
        }
      }
    }
    std::vector<std::string> history;
    const std::size_t first = words.size() > 2 ? words.size() - 2 : 0;
    for (std::size_t i = first; i < words.size(); ++i) history.push_back(words[i]);

    if (!history.empty() &&
        ((!prefix.empty() && prefix.back() == ' ') || w.empty())) {
      const Dense256 d = language(history, w);
      const bool allowed =
          ctx.empty() || is_upper(ctx.back()) || ctx.back() == ' ' ||
          ctx.back() == '\'';
      if (d.total > 0 && allowed) {
        q = mix(q, d, 55, 100);
      }
    }

    if (near_start) {
      const auto start = ng.find('\x01' + std::string(ctx));
      if (start != ng.end()) {
        const auto n = start->second.total;
        q = mix_sparse(q, start->second, 85 * n, 100 * (n + 16));
      }
    }
    return {q, radio(ctx, q)};
  }

  Prob predict(std::string_view ctx) const {
    Prob p;
    p.fill(1000000 / static_cast<std::int64_t>(kAlphabetSize));

    const auto empty = ng.find("");
    if (empty != ng.end()) p = mix_sparse(p, empty->second, 99, 100);

    for (int k = 1; k <= std::min<int>(static_cast<int>(ctx.size()), 5); ++k) {
      const auto found = ng.find(ctx.substr(ctx.size() - static_cast<std::size_t>(k)));
      if (found != ng.end()) {
        const std::int64_t n = found->second.total;
        p = mix_sparse(p, found->second, n, n + 3);
      }
    }

    std::size_t word_start = ctx.size();
    while (word_start > 0 && is_upper(ctx[word_start - 1])) --word_start;
    const std::string_view w = ctx.substr(word_start);
    const std::string_view before = ctx.substr(0, word_start);

    std::optional<std::string> last;
    if (!before.empty() && before.back() == ' ') {
      const std::size_t end = before.size() - 1;
      std::size_t start = end;
      while (start > 0 && is_upper(before[start - 1])) --start;
      if (start < end) last = std::string(before.substr(start, end - start));
    }

    Prob q = p;
    if (!w.empty()) {
      for (int k = 1; k <= std::min<int>(static_cast<int>(w.size()), 4); ++k) {
        const auto found = tail.find(w.substr(w.size() - static_cast<std::size_t>(k)));
        if (found != tail.end()) q = mix_sparse(q, found->second, 16, 100);
      }
    }

    const auto d = lex.find(w);
    if (d != lex.end()) {
      Prob r = mix_sparse(q, d->second, 1, 1);
      if (last) {
        const auto& tree = following(*last);
        const auto b = tree.find(std::string(w));
        if (b != tree.end() && d->second.total > 0) {
          const __int128 rel_wide =
              static_cast<__int128>(b->second.total) * lex_total /
              d->second.total;
          const std::int64_t rel = static_cast<std::int64_t>(rel_wide);
          const auto root = tree.find(std::string());
          const std::int64_t scale =
              (root != tree.end()) ? root->second.total : 0;
          r = mix_sparse(r, b->second, rel * 3, rel * 10 + scale * 3);
        }
      }
      if (!w.empty()) {
        const std::int64_t space = r[0];
        r[0] = space * 89 / 100;
        const char* punctuation = ".,?!";
        const int shares[] = {5, 4, 1, 1};
        for (int i = 0; i < 4; ++i) {
          r[static_cast<std::size_t>(alphabet_index(punctuation[i]))] +=
              space * shares[i] / 100;
        }
      }
      std::int64_t weight = w.empty() ? 72 : 83;
      if (!w.empty() && before.empty()) weight = 73;
      if (!before.empty() && is_digit(before.back())) weight = 12;
      q = mix_prob(q, r, weight, 100);
    }

    auto blend = [&q](std::string_view chars, int percent) {
      Dense256 dense;
      for (char c : chars) {
        const std::uint8_t byte =
            static_cast<std::uint8_t>(static_cast<unsigned char>(c));
        dense.a[byte] += 1;
        dense.total += 1;
      }
      q = mix(q, dense, percent, 100);
    };

    std::string_view token = ctx;
    const std::size_t last_space = ctx.rfind(' ');
    if (last_space != std::string_view::npos) token = ctx.substr(last_space + 1);

    if (match_callsign(token, 2)) {
      blend(kLetters, 86);
      if (is_upper(token.back())) blend(" ", 21);
    } else if (!ctx.empty() && is_digit(ctx.back())) {
      std::string chars = std::string(kDigits) + "      .-/";
      blend(chars, 68);
    } else if (ctx.size() >= 2 && is_digit(ctx[ctx.size() - 2]) &&
               (ctx.back() == '.' || ctx.back() == ',' || ctx.back() == '-' ||
                ctx.back() == '/')) {
      blend(kDigits, 71);
    } else if (!ctx.empty() &&
               (ctx.back() == '.' || ctx.back() == ',' || ctx.back() == '!' ||
                ctx.back() == '?' || ctx.back() == ')' || ctx.back() == '"' ||
                ctx.back() == ':' || ctx.back() == ';')) {
      std::string chars = std::string("       ") + ctx.back() + ")";
      blend(chars, 79);
    } else if (ctx.size() >= 1 && ctx.back() == '(') {
      blend(kLetters, 40);
    }

    if (w.size() == 1 || w.size() == 2) {
      blend(kDigits, before.empty() ? 6 : 2);
    }
    if (w.empty() && (ctx.empty() || ctx.back() == ' ')) blend(kDigits, 4);
    blend(".,?!'\"()-/:;", 1);

    Prob out;
    for (std::size_t i = 0; i < kAlphabetSize; ++i) {
      out[i] = std::max<std::int64_t>(1, q[i]);
    }
    return out;
  }

  std::int64_t odds(std::string_view ctx) const {
    if (ctx.empty()) return 125000;
    std::string key(ctx);
    const auto cached = odds_cache.find(key);
    if (cached != odds_cache.end()) return cached->second;

    const std::int64_t prior = odds(ctx.substr(0, ctx.size() - 1));
    const int index = alphabet_index(ctx.back());
    std::int64_t result;
    if (index < 0) {
      result = prior;
    } else {
      const auto [a, b] = experts(ctx.substr(0, ctx.size() - 1));
      const __int128 x =
          static_cast<__int128>(prior) *
          std::max<std::int64_t>(1, b[static_cast<std::size_t>(index)]);
      const __int128 y =
          static_cast<__int128>(1000000 - prior) *
          std::max<std::int64_t>(1, a[static_cast<std::size_t>(index)]);
      std::int64_t value =
          static_cast<std::int64_t>(static_cast<__int128>(1000000) * x / (x + y));
      value = std::clamp<std::int64_t>(value, 500, 999500);
      result = value;
    }
    if (odds_cache.size() >= 12000) odds_cache.clear();
    odds_cache.emplace(key, result);
    return result;
  }

  std::array<std::uint32_t, 64> cdf(std::string_view ctx) const {
    std::string key(ctx);
    const auto cached = cdf_cache.find(key);
    if (cached != cdf_cache.end()) return cached->second;

    const auto [a, b] = experts(ctx);
    const std::int64_t x = odds(ctx);
    std::array<std::uint32_t, 64> cum{};
    std::uint64_t accumulator = 0;
    for (std::size_t i = 0; i < kAlphabetSize; ++i) {
      const __int128 value = static_cast<__int128>(a[i]) * (1000000 - x) +
                             static_cast<__int128>(b[i]) * x;
      std::int64_t p = static_cast<std::int64_t>(value / 1000000);
      if (p < 1) p = 1;
      accumulator += static_cast<std::uint64_t>(p);
      cum[i + 1] = static_cast<std::uint32_t>(accumulator);
    }
    cum[63] = static_cast<std::uint32_t>(accumulator + 1400);

    if (cdf_cache.size() >= 4096) cdf_cache.clear();
    cdf_cache.emplace(key, cum);
    return cum;
  }

  std::vector<std::vector<std::uint8_t>> pack(std::string_view text,
                                              int k) const {
    if (k != 12 && k != 14) {
      throw std::invalid_argument("JS16 120 payload size must be 12 or 14");
    }
    const std::uint8_t* data =
        reinterpret_cast<const std::uint8_t*>(text.data());
    const std::size_t size = text.size();
    if (!valid_utf8(std::span(data, size))) {
      throw std::invalid_argument("JS16 120 text must be UTF-8");
    }
    const int bits = 8 * k;

    std::deque<std::size_t> pending;
    pending.push_back(0);
    std::unordered_map<std::size_t, std::pair<std::size_t, U256>> parent;

    std::array<std::uint32_t, 257> escape{};
    for (std::size_t i = 0; i < escape.size(); ++i) {
      escape[i] = static_cast<std::uint32_t>(i);
    }
    const std::span<const std::uint32_t> escape_span(escape);
    const U256 two = U256::from_u64(2);
    const U256 one = U256::from_u64(1);

    while (!pending.empty()) {
      const std::size_t start = pending.front();
      pending.pop_front();
      std::size_t pos = start;
      U256 lo = U256::from_u64(0);
      U256 hi = detail::pow2(bits);
      std::vector<std::pair<std::size_t, U256>> breaks;
      std::string ctx;
      LetterCase letter_case;

      while (pos < size && two < hi.sub(lo)) {
        const std::uint8_t byte = data[pos];
        const char c = upper_ascii(static_cast<char>(byte));
        const bool lower = is_lower(static_cast<char>(byte));
        const int symbol_index = alphabet_index(c);
        const bool escaped = symbol_index < 0;
        const int symbol = escaped ? static_cast<int>(kAlphabetSize) : symbol_index;
        const auto cum = cdf(ctx);

        U256 a;
        U256 b;
        subdivide(lo.add_u64(1), hi.sub_u64(1), cum, symbol, a, b);
        if (escaped) {
          U256 a2;
          U256 b2;
          subdivide(a, b, escape_span, byte, a2, b2);
          a = a2;
          b = b2;
        } else if (is_upper(c)) {
          U256 a2;
          U256 b2;
          subdivide(a, b, letter_case.cdf(), lower ? 1 : 0, a2, b2);
          a = a2;
          b = b2;
        }
        const std::size_t threshold = (pos + 1 == size) ? 1 : 2;
        if (b.sub(a) < U256::from_u64(threshold)) break;

        lo = a;
        hi = b;
        ++pos;
        if (is_upper(c)) letter_case.observe(lower);
        ctx += escaped ? '~' : c;
        if (ctx.size() > 48) ctx.erase(0, ctx.size() - 48);
        if (!escaped && c == ' ' && pos < size) {
          breaks.emplace_back(pos, hi.sub_u64(1));
        }
      }

      if (pos == size) {
        std::vector<U256> path;
        path.push_back(lo);
        std::size_t at = start;
        while (at != 0) {
          const auto it = parent.find(at);
          at = it->second.first;
          path.push_back(it->second.second);
        }
        std::reverse(path.begin(), path.end());
        std::vector<std::vector<std::uint8_t>> frames;
        frames.reserve(path.size());
        for (const U256& value : path) {
          std::vector<std::uint8_t> frame(static_cast<std::size_t>(k));
          value.to_be(frame.data(), frame.size());
          frames.push_back(std::move(frame));
        }
        return frames;
      }

      if (start == pos) {
        throw std::runtime_error("JS16 120 pack made no progress");
      }
      breaks.emplace_back(pos, hi.sub_u64(1));
      for (auto it = breaks.rbegin(); it != breaks.rend(); ++it) {
        if (parent.find(it->first) == parent.end()) {
          parent.emplace(it->first, std::make_pair(start, it->second));
          pending.push_back(it->first);
        }
      }
    }
    throw std::runtime_error("JS16 120 pack failed");
  }

  std::optional<UnpackedFrame> unpack(
      std::span<const std::uint8_t> frame, int prefix_bits = -1,
      std::vector<std::vector<std::uint8_t>>* boundaries = nullptr) const {
    if (frame.size() != 12 && frame.size() != 14) return std::nullopt;
    const int bits = static_cast<int>(frame.size()) * 8;
    const bool preview = prefix_bits >= 0;
    if (prefix_bits > bits) return std::nullopt;
    const int tail = preview ? bits - prefix_bits : 0;
    const U256 mask = detail::pow2(tail).sub_u64(1);
    U256 v = U256::from_be(frame.data(), frame.size());
    for (std::size_t i = 0; i < v.limb.size(); ++i) v.limb[i] &= ~mask.limb[i];
    const U256 last = v.add(mask);
    U256 lo = U256::from_u64(0);
    U256 hi = detail::pow2(bits);
    std::string ctx;
    LetterCase letter_case;
    std::array<std::uint32_t, 257> escape{};
    for (std::size_t i = 0; i < escape.size(); ++i) {
      escape[i] = static_cast<std::uint32_t>(i);
    }

    UnpackedFrame out;
    for (int guard = 0; guard < (preview ? 1024 : 1100); ++guard) {
      if (boundaries && !out.bytes.empty()) {
        lo.to_be(boundaries->emplace_back(frame.size()).data(), frame.size());
        hi.sub_u64(1).to_be(boundaries->emplace_back(frame.size()).data(),
                            frame.size());
      }
      if (preview && (v == lo || hi.sub_u64(1) <= last)) return out;
      if (v == lo) return out;
      if (v == hi.sub_u64(1)) {
        if (out.bytes.empty()) return std::nullopt;
        out.more = true;
        return out;
      }
      const auto cum = cdf(ctx);
      const int symbol = detail::decode_symbol(v, lo, hi, cum);
      if (hi <= last) return preview ? std::optional(std::move(out)) : std::nullopt;
      if (symbol == static_cast<int>(kAlphabetSize)) {
        std::span<const std::uint32_t> escape_span(escape);
        const int byte = detail::decode_range(v, lo, hi, escape_span);
        if (hi <= last || byte < 0 || byte > 255 ||
            alphabet_index(upper_ascii(static_cast<char>(byte))) >= 0) {
          return preview ? std::optional(std::move(out)) : std::nullopt;
        }
        out.bytes.push_back(static_cast<std::uint8_t>(byte));
        ctx += '~';
      } else {
        const char c = kAlphabet[symbol];
        bool lower = false;
        if (is_upper(c)) {
          lower = detail::decode_range(v, lo, hi, letter_case.cdf()) != 0;
          if (hi <= last) return preview ? std::optional(std::move(out)) : std::nullopt;
          letter_case.observe(lower);
        }
        out.bytes.push_back(static_cast<std::uint8_t>(lower ? c - 'A' + 'a' : c));
        ctx += c;
      }
      if (ctx.size() > 48) ctx.erase(0, ctx.size() - 48);
    }
    return preview ? std::optional(std::move(out)) : std::nullopt;
  }
};

Codec Codec::from_bytes(std::span<const std::uint8_t> data) {
  Reader reader{data};
  if (reader.bytes(8) != "J8NXMDL1") {
    throw std::runtime_error("js16_120 model magic mismatch");
  }
  if (reader.u32() != 2) {
    throw std::runtime_error("js16_120 requires the revision 2 model");
  }
  if (data.size() != kModelBytes || crc32(data) != kModelCrc) {
    throw std::runtime_error("js16_120 model does not match the revision 2 tables");
  }

  auto impl = std::make_shared<Impl>();
  const std::string_view alphabet = reader.bytes(reader.u32());
  impl->alphabet = std::string(alphabet);
  if (impl->alphabet != kAlphabet) {
    throw std::runtime_error("js16_120 model alphabet mismatch");
  }
  impl->lex_total = static_cast<std::int64_t>(reader.u64());

  const std::uint32_t string_count = reader.u32();
  impl->strings.reserve(string_count);
  std::vector<std::string_view> string_views;
  string_views.reserve(string_count);
  for (std::uint32_t i = 0; i < string_count; ++i) {
    impl->strings.emplace_back(reader.bytes(reader.u32()));
  }
  for (const auto& text : impl->strings) {
    string_views.emplace_back(text.data(), text.size());
  }

  auto read_counts = [&reader](std::unordered_map<std::string_view, SparseCounts>& target,
                               const std::vector<std::string_view>& strings) {
    const std::uint32_t count = reader.u32();
    for (std::uint32_t i = 0; i < count; ++i) {
      const std::uint32_t id = reader.u32();
      const std::uint32_t entries = reader.u32();
      SparseCounts& counts = target[strings.at(id)];
      for (std::uint32_t j = 0; j < entries; ++j) {
        const std::uint8_t symbol = reader.u8();
        const std::uint32_t value = reader.u32();
        counts.add(symbol, value);
      }
    }
  };
  read_counts(impl->ng, string_views);
  read_counts(impl->lex, string_views);
  read_counts(impl->tail, string_views);

  const std::uint32_t pair_count = reader.u32();
  for (std::uint32_t i = 0; i < pair_count; ++i) {
    const std::uint32_t a = reader.u32();
    const std::uint32_t b = reader.u32();
    const std::uint32_t n = reader.u32();
    impl->pairs_by_a[string_views.at(a)].emplace_back(string_views.at(b), n);
  }

  const std::uint32_t context_count = reader.u32();
  for (std::uint32_t i = 0; i < context_count; ++i) {
    const std::uint32_t key = reader.u32();
    const std::uint32_t entries = reader.u32();
    auto& list = impl->conditional_weights[string_views.at(key)];
    list.reserve(entries);
    for (std::uint32_t j = 0; j < entries; ++j) {
      const std::uint32_t word = reader.u32();
      const std::uint32_t weight = reader.u32();
      list.emplace_back(string_views.at(word), weight);
    }
  }

  impl->build_radio_prefix();
  return Codec(std::move(impl));
}

Codec Codec::load(std::string const& path) {
  std::ifstream stream(path, std::ios::binary);
  if (!stream) throw std::runtime_error("js16_120 model not found: " + path);
  std::vector<std::uint8_t> data((std::istreambuf_iterator<char>(stream)),
                                 std::istreambuf_iterator<char>());
  return from_bytes(data);
}

std::array<std::uint32_t, 64> Codec::cdf(std::string_view context) const {
  if (!impl_) return {};
  return impl_->cdf(context);
}

std::vector<std::vector<std::uint8_t>> Codec::pack(std::string_view text,
                                                   int k) const {
  if (!impl_) throw std::runtime_error("js16_120 codec not loaded");
  return impl_->pack(text, k);
}

std::optional<UnpackedFrame> Codec::unpack(
    std::span<const std::uint8_t> frame) const {
  if (!impl_) return std::nullopt;
  return impl_->unpack(frame);
}

std::string Codec::preview(std::span<const std::uint8_t> frame, int bits) const {
  if (!impl_ || bits < 0) return {};
  const auto decoded = impl_->unpack(frame, bits);
  return decoded ? std::string(decoded->bytes.begin(), decoded->bytes.end())
                 : std::string{};
}

std::vector<std::vector<std::uint8_t>> Codec::frame_boundaries(
    std::span<const std::uint8_t> frame, int bits) const {
  std::vector<std::vector<std::uint8_t>> candidates;
  if (impl_ && bits >= 0) impl_->unpack(frame, bits, &candidates);
  return candidates;
}

std::optional<std::string> Codec::join(
    std::span<const std::vector<std::uint8_t>> frames) const {
  std::vector<std::uint8_t> data;
  bool more = true;
  for (const auto& frame : frames) {
    if (!more) return std::nullopt;
    auto decoded = unpack(frame);
    if (!decoded) return std::nullopt;
    data.insert(data.end(), decoded->bytes.begin(), decoded->bytes.end());
    more = decoded->more;
  }
  if (more) return std::nullopt;
  if (!valid_utf8(data)) return std::nullopt;
  return std::string(data.begin(), data.end());
}

}  // namespace js8core::js16_120
