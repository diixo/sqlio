#include "sql/complete.h"

#include "sql/lexer.h"

#include <cstddef>
#include <cstdint>

namespace sqlio {
namespace sql {
namespace {

// complete.c's tokens.
enum Token : std::uint8_t { kSemi, kWs, kOther, kExplain, kCreate, kTemp, kTrigger, kEnd };

// complete.c's transitions: [state][token]. States: 0 invalid, 1 start (a
// complete statement), 2 normal, 3 after EXPLAIN, 4 after CREATE, 5 in a
// trigger, 6 a semicolon in a trigger, 7 after END in a trigger.
constexpr std::uint8_t kTransitions[8][8] = {
    /*              SEMI WS OTHER EXPLAIN CREATE TEMP TRIGGER END */
    /* 0 invalid */ {1, 0, 2, 3, 4, 2, 2, 2},
    /* 1 start   */ {1, 1, 2, 3, 4, 2, 2, 2},
    /* 2 normal  */ {1, 2, 2, 2, 2, 2, 2, 2},
    /* 3 explain */ {1, 3, 3, 2, 4, 2, 2, 2},
    /* 4 create  */ {1, 4, 2, 2, 2, 4, 5, 2},
    /* 5 trigger */ {6, 5, 5, 5, 5, 5, 5, 5},
    /* 6 semi    */ {6, 6, 5, 5, 5, 5, 5, 7},
    /* 7 end     */ {1, 7, 5, 5, 5, 5, 5, 5},
};

unsigned char lower(unsigned char c) noexcept { return c >= 'A' && c <= 'Z' ? static_cast<unsigned char>(c + 32) : c; }

// The identifier at `z`, of `n` bytes, is `word` (lower case), ignoring ASCII case.
bool is_word(const unsigned char* z, std::size_t n, const char* word) noexcept {
  for (std::size_t i = 0; i < n; ++i) {
    if (word[i] == '\0' || lower(z[i]) != static_cast<unsigned char>(word[i])) return false;
  }
  return word[n] == '\0';
}

}  // namespace

bool complete(const char* sql) noexcept {
  std::uint8_t state = 0;
  const auto* z = reinterpret_cast<const unsigned char*>(sql);
  while (*z != '\0') {
    Token token = kOther;
    switch (*z) {
      case ';':
        token = kSemi;
        break;
      case ' ':
      case '\r':
      case '\t':
      case '\n':
      case '\f':
        token = kWs;
        break;
      case '/':  // a C-style comment, or an operator
        if (z[1] != '*') break;
        z += 2;
        while (z[0] != '\0' && (z[0] != '*' || z[1] != '/')) ++z;
        if (z[0] == '\0') return false;
        ++z;
        token = kWs;
        break;
      case '-':  // an SQL comment, or an operator
        if (z[1] != '-') break;
        while (*z != '\0' && *z != '\n') ++z;
        if (*z == '\0') return false;  // a comment open at the end: pending, as SQLite 3.55
        token = kWs;
        break;
      case '[':  // a Microsoft-style name
        ++z;
        while (*z != '\0' && *z != ']') ++z;
        if (*z == '\0') return false;
        break;
      case '`':
      case '"':
      case '\'': {  // a string or a quoted name
        const unsigned char quote = *z;
        ++z;
        while (*z != '\0' && *z != quote) ++z;
        if (*z == '\0') return false;
        break;
      }
      default:
        if (is_id_char(*z)) {
          std::size_t n = 1;
          while (is_id_char(z[n])) ++n;
          switch (*z) {
            case 'c':
            case 'C':
              if (is_word(z, n, "create")) token = kCreate;
              break;
            case 't':
            case 'T':
              if (is_word(z, n, "trigger")) {
                token = kTrigger;
              } else if (is_word(z, n, "temp") || is_word(z, n, "temporary")) {
                token = kTemp;
              }
              break;
            case 'e':
            case 'E':
              if (is_word(z, n, "end")) {
                token = kEnd;
              } else if (is_word(z, n, "explain")) {
                token = kExplain;
              }
              break;
            default:
              break;
          }
          z += n - 1;
        }
        break;
    }
    state = kTransitions[state][token];
    ++z;
  }
  return state == 1;
}

}  // namespace sql
}  // namespace sqlio
