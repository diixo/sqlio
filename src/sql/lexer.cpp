#include "sql/lexer.h"

#include <cstring>

namespace sqlite_mt {
namespace sql {
namespace {

// SQLite's character classes (aiClass in tokenize.c, ASCII build).
enum CharClass : unsigned char {
  kCcX = 0,         // 'x' or 'X': a BLOB literal or a name
  kCcKywd0 = 1,     // the first letter of a keyword
  kCcKywd = 2,      // a letter or '_' that may appear in a keyword
  kCcDigit = 3,
  kCcDollar = 4,
  kCcVaralpha = 5,  // '@', '#', ':'
  kCcVarnum = 6,    // '?'
  kCcSpace = 7,
  kCcQuote = 8,     // '"', '\'', '`'
  kCcQuote2 = 9,    // '['
  kCcPipe = 10,
  kCcMinus = 11,
  kCcLt = 12,
  kCcGt = 13,
  kCcEq = 14,
  kCcBang = 15,
  kCcSlash = 16,
  kCcLp = 17,
  kCcRp = 18,
  kCcSemi = 19,
  kCcPlus = 20,
  kCcStar = 21,
  kCcPercent = 22,
  kCcComma = 23,
  kCcAnd = 24,
  kCcTilda = 25,
  kCcDot = 26,
  kCcId = 27,       // bytes of 0x80 and above
  kCcIllegal = 28,
  kCcNul = 29,
  kCcBom = 30,      // 0xEF, the first byte of a UTF-8 byte order mark
};

const unsigned char kClass[256] = {
    29, 28, 28, 28, 28, 28, 28, 28, 28, 7,  7,  28, 7,  7,  28, 28,  // 0x
    28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28,  // 1x
    7,  15, 8,  5,  4,  22, 24, 8,  17, 18, 21, 20, 23, 11, 26, 16,  // 2x
    3,  3,  3,  3,  3,  3,  3,  3,  3,  3,  5,  19, 12, 14, 13, 6,   // 3x
    5,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,   // 4x
    1,  1,  1,  1,  1,  1,  1,  1,  0,  2,  2,  9,  28, 28, 28, 2,   // 5x
    8,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,   // 6x
    1,  1,  1,  1,  1,  1,  1,  1,  0,  2,  2,  28, 10, 28, 25, 28,  // 7x
    27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27,  // 8x
    27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27,  // 9x
    27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27,  // Ax
    27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27,  // Bx
    27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27,  // Cx
    27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27,  // Dx
    27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 30,  // Ex
    27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27,  // Fx
};

constexpr unsigned char kDigitSeparator = '_';

// sqlite3Isspace, sqlite3Isdigit, sqlite3Isxdigit (sqlite3CtypeMap).
bool is_space(unsigned char c) { return c == ' ' || (c >= '\t' && c <= '\r'); }
bool is_digit(unsigned char c) { return c >= '0' && c <= '9'; }
bool is_xdigit(unsigned char c) {
  return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

struct Keyword {
  const char* name;  // upper case, sorted
  Tk type;
};

const Keyword kKeywords[] = {
    {"ABORT", Tk::kAbort},
    {"ACTION", Tk::kAction},
    {"ADD", Tk::kAdd},
    {"AFTER", Tk::kAfter},
    {"ALL", Tk::kAll},
    {"ALTER", Tk::kAlter},
    {"ALWAYS", Tk::kAlways},
    {"ANALYZE", Tk::kAnalyze},
    {"AND", Tk::kAnd},
    {"AS", Tk::kAs},
    {"ASC", Tk::kAsc},
    {"ATTACH", Tk::kAttach},
    {"AUTOINCREMENT", Tk::kAutoincr},
    {"BEFORE", Tk::kBefore},
    {"BEGIN", Tk::kBegin},
    {"BETWEEN", Tk::kBetween},
    {"BY", Tk::kBy},
    {"CASCADE", Tk::kCascade},
    {"CASE", Tk::kCase},
    {"CAST", Tk::kCast},
    {"CHECK", Tk::kCheck},
    {"COLLATE", Tk::kCollate},
    {"COLUMN", Tk::kColumnkw},
    {"COMMIT", Tk::kCommit},
    {"CONFLICT", Tk::kConflict},
    {"CONSTRAINT", Tk::kConstraint},
    {"CREATE", Tk::kCreate},
    {"CROSS", Tk::kJoinKw},
    {"CURRENT", Tk::kCurrent},
    {"CURRENT_DATE", Tk::kCtimeKw},
    {"CURRENT_TIME", Tk::kCtimeKw},
    {"CURRENT_TIMESTAMP", Tk::kCtimeKw},
    {"DATABASE", Tk::kDatabase},
    {"DEFAULT", Tk::kDefault},
    {"DEFERRABLE", Tk::kDeferrable},
    {"DEFERRED", Tk::kDeferred},
    {"DELETE", Tk::kDelete},
    {"DESC", Tk::kDesc},
    {"DETACH", Tk::kDetach},
    {"DISTINCT", Tk::kDistinct},
    {"DO", Tk::kDo},
    {"DROP", Tk::kDrop},
    {"EACH", Tk::kEach},
    {"ELSE", Tk::kElse},
    {"END", Tk::kEnd},
    {"ESCAPE", Tk::kEscape},
    {"EXCEPT", Tk::kExcept},
    {"EXCLUDE", Tk::kExclude},
    {"EXCLUSIVE", Tk::kExclusive},
    {"EXISTS", Tk::kExists},
    {"EXPLAIN", Tk::kExplain},
    {"FAIL", Tk::kFail},
    {"FILTER", Tk::kFilter},
    {"FIRST", Tk::kFirst},
    {"FOLLOWING", Tk::kFollowing},
    {"FOR", Tk::kFor},
    {"FOREIGN", Tk::kForeign},
    {"FROM", Tk::kFrom},
    {"FULL", Tk::kJoinKw},
    {"GENERATED", Tk::kGenerated},
    {"GLOB", Tk::kLikeKw},
    {"GROUP", Tk::kGroup},
    {"GROUPS", Tk::kGroups},
    {"HAVING", Tk::kHaving},
    {"IF", Tk::kIf},
    {"IGNORE", Tk::kIgnore},
    {"IMMEDIATE", Tk::kImmediate},
    {"IN", Tk::kIn},
    {"INDEX", Tk::kIndex},
    {"INDEXED", Tk::kIndexed},
    {"INITIALLY", Tk::kInitially},
    {"INNER", Tk::kJoinKw},
    {"INSERT", Tk::kInsert},
    {"INSTEAD", Tk::kInstead},
    {"INTERSECT", Tk::kIntersect},
    {"INTO", Tk::kInto},
    {"IS", Tk::kIs},
    {"ISNULL", Tk::kIsnull},
    {"JOIN", Tk::kJoin},
    {"KEY", Tk::kKey},
    {"LAST", Tk::kLast},
    {"LEFT", Tk::kJoinKw},
    {"LIKE", Tk::kLikeKw},
    {"LIMIT", Tk::kLimit},
    {"MATCH", Tk::kMatch},
    {"MATERIALIZED", Tk::kMaterialized},
    {"NATURAL", Tk::kJoinKw},
    {"NO", Tk::kNo},
    {"NOT", Tk::kNot},
    {"NOTHING", Tk::kNothing},
    {"NOTNULL", Tk::kNotnull},
    {"NULL", Tk::kNull},
    {"NULLS", Tk::kNulls},
    {"OF", Tk::kOf},
    {"OFFSET", Tk::kOffset},
    {"ON", Tk::kOn},
    {"OR", Tk::kOr},
    {"ORDER", Tk::kOrder},
    {"OTHERS", Tk::kOthers},
    {"OUTER", Tk::kJoinKw},
    {"OVER", Tk::kOver},
    {"PARTITION", Tk::kPartition},
    {"PLAN", Tk::kPlan},
    {"PRAGMA", Tk::kPragma},
    {"PRECEDING", Tk::kPreceding},
    {"PRIMARY", Tk::kPrimary},
    {"QUERY", Tk::kQuery},
    {"RAISE", Tk::kRaise},
    {"RANGE", Tk::kRange},
    {"RECURSIVE", Tk::kRecursive},
    {"REFERENCES", Tk::kReferences},
    {"REGEXP", Tk::kLikeKw},
    {"REINDEX", Tk::kReindex},
    {"RELEASE", Tk::kRelease},
    {"RENAME", Tk::kRename},
    {"REPLACE", Tk::kReplace},
    {"RESTRICT", Tk::kRestrict},
    {"RETURNING", Tk::kReturning},
    {"RIGHT", Tk::kJoinKw},
    {"ROLLBACK", Tk::kRollback},
    {"ROW", Tk::kRow},
    {"ROWS", Tk::kRows},
    {"SAVEPOINT", Tk::kSavepoint},
    {"SELECT", Tk::kSelect},
    {"SET", Tk::kSet},
    {"TABLE", Tk::kTable},
    {"TEMP", Tk::kTemp},
    {"TEMPORARY", Tk::kTemp},
    {"THEN", Tk::kThen},
    {"TIES", Tk::kTies},
    {"TO", Tk::kTo},
    {"TRANSACTION", Tk::kTransaction},
    {"TRIGGER", Tk::kTrigger},
    {"UNBOUNDED", Tk::kUnbounded},
    {"UNION", Tk::kUnion},
    {"UNIQUE", Tk::kUnique},
    {"UPDATE", Tk::kUpdate},
    {"USING", Tk::kUsing},
    {"VACUUM", Tk::kVacuum},
    {"VALUES", Tk::kValues},
    {"VIEW", Tk::kView},
    {"VIRTUAL", Tk::kVirtual},
    {"WHEN", Tk::kWhen},
    {"WHERE", Tk::kWhere},
    {"WINDOW", Tk::kWindow},
    {"WITH", Tk::kWith},
    {"WITHOUT", Tk::kWithout},
};
constexpr std::size_t kKeywordCount = sizeof kKeywords / sizeof kKeywords[0];

unsigned char upper(unsigned char c) { return c >= 'a' && c <= 'z' ? static_cast<unsigned char>(c - 'a' + 'A') : c; }

// Compares `word` (any case) with an upper-case keyword.
int compare_keyword(std::string_view word, const char* keyword) {
  std::size_t i = 0;
  for (; i < word.size() && keyword[i] != 0; ++i) {
    const unsigned char a = upper(static_cast<unsigned char>(word[i]));
    const auto b = static_cast<unsigned char>(keyword[i]);
    if (a != b) return a < b ? -1 : 1;
  }
  if (i < word.size()) return 1;
  return keyword[i] == 0 ? 0 : -1;
}

}  // namespace

bool is_id_char(unsigned char c) noexcept {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || is_digit(c) || c == '_' || c == '$' || c >= 0x80;
}

Tk keyword_code(std::string_view word) noexcept {
  std::size_t lo = 0;
  std::size_t hi = kKeywordCount;
  while (lo < hi) {
    const std::size_t mid = lo + (hi - lo) / 2;
    const int c = compare_keyword(word, kKeywords[mid].name);
    if (c == 0) return kKeywords[mid].type;
    if (c < 0) {
      hi = mid;
    } else {
      lo = mid + 1;
    }
  }
  return Tk::kId;
}

std::size_t keyword_count() noexcept { return kKeywordCount; }

std::string_view keyword_name(std::size_t i) noexcept { return kKeywords[i].name; }

bool falls_back_to_id(Tk type) noexcept {
  switch (type) {
    case Tk::kAbort: case Tk::kAction: case Tk::kAfter: case Tk::kAnalyze: case Tk::kAsc:
    case Tk::kAttach: case Tk::kBefore: case Tk::kBegin: case Tk::kBy: case Tk::kCascade:
    case Tk::kCast: case Tk::kColumnkw: case Tk::kConflict: case Tk::kDatabase: case Tk::kDeferred:
    case Tk::kDesc: case Tk::kDetach: case Tk::kDo: case Tk::kEach: case Tk::kEnd:
    case Tk::kExclusive: case Tk::kExplain: case Tk::kFail: case Tk::kFor: case Tk::kIgnore:
    case Tk::kImmediate: case Tk::kInitially: case Tk::kInstead: case Tk::kLikeKw: case Tk::kMatch:
    case Tk::kNo: case Tk::kPlan: case Tk::kQuery: case Tk::kKey: case Tk::kOf:
    case Tk::kOffset: case Tk::kPragma: case Tk::kRaise: case Tk::kRecursive: case Tk::kRelease:
    case Tk::kReplace: case Tk::kRestrict: case Tk::kRow: case Tk::kRows: case Tk::kRollback:
    case Tk::kSavepoint: case Tk::kTemp: case Tk::kTrigger: case Tk::kVacuum: case Tk::kView:
    case Tk::kVirtual: case Tk::kWith: case Tk::kWithout: case Tk::kNulls: case Tk::kFirst:
    case Tk::kLast: case Tk::kCurrent: case Tk::kFollowing: case Tk::kPartition: case Tk::kPreceding:
    case Tk::kRange: case Tk::kUnbounded: case Tk::kExclude: case Tk::kGroups: case Tk::kOthers:
    case Tk::kTies: case Tk::kGenerated: case Tk::kAlways: case Tk::kMaterialized: case Tk::kReindex:
    case Tk::kRename: case Tk::kCtimeKw: case Tk::kIf:
      return true;
    default:
      return false;
  }
}

std::size_t get_token(const unsigned char* z, Tk* type) noexcept {
  std::size_t i = 0;
  unsigned char c = 0;
  switch (kClass[z[0]]) {
    case kCcSpace:
      for (i = 1; is_space(z[i]); ++i) {
      }
      *type = Tk::kSpace;
      return i;
    case kCcMinus:
      if (z[1] == '-') {
        for (i = 2; (c = z[i]) != 0 && c != '\n'; ++i) {
        }
        *type = Tk::kComment;
        return i;
      }
      if (z[1] == '>') {
        *type = Tk::kPtr;
        return 2 + (z[2] == '>' ? 1 : 0);
      }
      *type = Tk::kMinus;
      return 1;
    case kCcLp: *type = Tk::kLp; return 1;
    case kCcRp: *type = Tk::kRp; return 1;
    case kCcSemi: *type = Tk::kSemi; return 1;
    case kCcPlus: *type = Tk::kPlus; return 1;
    case kCcStar: *type = Tk::kStar; return 1;
    case kCcSlash:
      if (z[1] != '*' || z[2] == 0) {
        *type = Tk::kSlash;
        return 1;
      }
      for (i = 3, c = z[2]; (c != '*' || z[i] != '/') && (c = z[i]) != 0; ++i) {
      }
      if (c != 0) ++i;
      *type = Tk::kComment;
      return i;
    case kCcPercent: *type = Tk::kRem; return 1;
    case kCcEq:
      *type = Tk::kEq;
      return 1 + (z[1] == '=' ? 1 : 0);
    case kCcLt:
      if ((c = z[1]) == '=') {
        *type = Tk::kLe;
        return 2;
      }
      if (c == '>') {
        *type = Tk::kNe;
        return 2;
      }
      if (c == '<') {
        *type = Tk::kLshift;
        return 2;
      }
      *type = Tk::kLt;
      return 1;
    case kCcGt:
      if ((c = z[1]) == '=') {
        *type = Tk::kGe;
        return 2;
      }
      if (c == '>') {
        *type = Tk::kRshift;
        return 2;
      }
      *type = Tk::kGt;
      return 1;
    case kCcBang:
      if (z[1] != '=') {
        *type = Tk::kIllegal;
        return 1;
      }
      *type = Tk::kNe;
      return 2;
    case kCcPipe:
      if (z[1] != '|') {
        *type = Tk::kBitor;
        return 1;
      }
      *type = Tk::kConcat;
      return 2;
    case kCcComma: *type = Tk::kComma; return 1;
    case kCcAnd: *type = Tk::kBitand; return 1;
    case kCcTilda: *type = Tk::kBitnot; return 1;
    case kCcQuote: {
      const unsigned char delim = z[0];
      for (i = 1; (c = z[i]) != 0; ++i) {
        if (c == delim) {
          if (z[i + 1] == delim) {
            ++i;
          } else {
            break;
          }
        }
      }
      if (c == '\'') {
        *type = Tk::kString;
        return i + 1;
      }
      if (c != 0) {
        *type = Tk::kId;
        return i + 1;
      }
      *type = Tk::kIllegal;
      return i;
    }
    case kCcDot:
      if (!is_digit(z[1])) {
        *type = Tk::kDot;
        return 1;
      }
      // A number that starts with '.'.
      [[fallthrough]];
    case kCcDigit: {
      *type = Tk::kInteger;
      if (z[0] == '0' && (z[1] == 'x' || z[1] == 'X') && is_xdigit(z[2])) {
        for (i = 3;; ++i) {
          if (!is_xdigit(z[i])) {
            if (z[i] != kDigitSeparator) break;
            *type = Tk::kQnumber;
          }
        }
      } else {
        for (i = 0;; ++i) {
          if (!is_digit(z[i])) {
            if (z[i] != kDigitSeparator) break;
            *type = Tk::kQnumber;
          }
        }
        if (z[i] == '.') {
          if (*type == Tk::kInteger) *type = Tk::kFloat;
          for (++i;; ++i) {
            if (!is_digit(z[i])) {
              if (z[i] != kDigitSeparator) break;
              *type = Tk::kQnumber;
            }
          }
        }
        if ((z[i] == 'e' || z[i] == 'E') &&
            (is_digit(z[i + 1]) || ((z[i + 1] == '+' || z[i + 1] == '-') && is_digit(z[i + 2])))) {
          if (*type == Tk::kInteger) *type = Tk::kFloat;
          for (i += 2;; ++i) {
            if (!is_digit(z[i])) {
              if (z[i] != kDigitSeparator) break;
              *type = Tk::kQnumber;
            }
          }
        }
      }
      while (is_id_char(z[i])) {
        *type = Tk::kIllegal;
        ++i;
      }
      return i;
    }
    case kCcQuote2:
      for (i = 1, c = z[0]; c != ']' && (c = z[i]) != 0; ++i) {
      }
      *type = c == ']' ? Tk::kId : Tk::kIllegal;
      return i;
    case kCcVarnum:
      *type = Tk::kVariable;
      for (i = 1; is_digit(z[i]); ++i) {
      }
      return i;
    case kCcDollar:
    case kCcVaralpha: {
      std::size_t n = 0;
      *type = Tk::kVariable;
      for (i = 1; (c = z[i]) != 0; ++i) {
        if (is_id_char(c)) {
          ++n;
        } else if (c == '(' && n > 0) {
          do {
            ++i;
          } while ((c = z[i]) != 0 && !is_space(c) && c != ')');
          if (c == ')') {
            ++i;
          } else {
            *type = Tk::kIllegal;
          }
          break;
        } else if (c == ':' && z[i + 1] == ':') {
          ++i;
        } else {
          break;
        }
      }
      if (n == 0) *type = Tk::kIllegal;
      return i;
    }
    case kCcKywd0: {
      if (kClass[z[1]] > kCcKywd) {
        i = 1;
        break;
      }
      for (i = 2; kClass[z[i]] <= kCcKywd; ++i) {
      }
      if (is_id_char(z[i])) {
        // Characters a keyword cannot hold: a name.
        ++i;
        break;
      }
      *type = keyword_code(std::string_view(reinterpret_cast<const char*>(z), i));
      return i;
    }
    case kCcX:
      if (z[1] == '\'') {
        *type = Tk::kBlob;
        for (i = 2; is_xdigit(z[i]); ++i) {
        }
        if (z[i] != '\'' || i % 2 != 0) {
          *type = Tk::kIllegal;
          while (z[i] != 0 && z[i] != '\'') ++i;
        }
        if (z[i] != 0) ++i;
        return i;
      }
      // No keyword starts with 'x': a name.
      [[fallthrough]];
    case kCcKywd:
    case kCcId:
      i = 1;
      break;
    case kCcBom:
      if (z[1] == 0xbb && z[2] == 0xbf) {
        *type = Tk::kSpace;
        return 3;
      }
      i = 1;
      break;
    case kCcNul:
      *type = Tk::kIllegal;
      return 0;
    default:
      *type = Tk::kIllegal;
      return 1;
  }
  while (is_id_char(z[i])) ++i;
  *type = Tk::kId;
  return i;
}

}  // namespace sql
}  // namespace sqlite_mt
