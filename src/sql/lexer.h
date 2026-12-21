#ifndef SQLITE_MT_SQL_LEXER_H
#define SQLITE_MT_SQL_LEXER_H

// SQL tokens as SQLite 3.55.0 splits text into them (docs/sql/spec.md §1;
// roadmap M4-3): a port of sqlite3GetToken (src/tokenize.c) with SQLite's
// character classes and its 147 keywords (tool/mkkeywordhash.c, in the
// default build). The parser decides what a token means where it stands:
// keywords that may be names, WINDOW, OVER and FILTER, digit separators.

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace sqlite_mt {
namespace sql {

// Token codes. The keyword codes are SQLite's: several keywords share one
// (JOIN_KW for CROSS, FULL, INNER, LEFT, NATURAL, OUTER, RIGHT; LIKE_KW for
// LIKE, GLOB, REGEXP; CTIME_KW for CURRENT_DATE, CURRENT_TIME,
// CURRENT_TIMESTAMP; TEMP for TEMP and TEMPORARY).
enum class Tk : std::uint8_t {
  // Not seen by the parser.
  kSpace,
  kComment,
  kIllegal,
  // Punctuation and operators.
  kSemi,
  kLp,
  kRp,
  kComma,
  kDot,
  kPlus,
  kMinus,
  kStar,
  kSlash,
  kRem,
  kConcat,
  kPtr,  // -> and ->>
  kEq,   // = and ==
  kNe,   // <> and !=
  kLt,
  kLe,
  kGt,
  kGe,
  kLshift,
  kRshift,
  kBitand,
  kBitor,
  kBitnot,
  // Literals and names.
  kInteger,
  kFloat,
  kQnumber,  // a number with digit separators ('_')
  kString,
  kBlob,
  kVariable,
  kId,
  // Keywords.
  kAbort,
  kAction,
  kAdd,
  kAfter,
  kAll,
  kAlter,
  kAlways,
  kAnalyze,
  kAnd,
  kAs,
  kAsc,
  kAttach,
  kAutoincr,
  kBefore,
  kBegin,
  kBetween,
  kBy,
  kCascade,
  kCase,
  kCast,
  kCheck,
  kCollate,
  kColumnkw,
  kCommit,
  kConflict,
  kConstraint,
  kCreate,
  kCtimeKw,
  kCurrent,
  kDatabase,
  kDefault,
  kDeferrable,
  kDeferred,
  kDelete,
  kDesc,
  kDetach,
  kDistinct,
  kDo,
  kDrop,
  kEach,
  kElse,
  kEnd,
  kEscape,
  kExcept,
  kExclude,
  kExclusive,
  kExists,
  kExplain,
  kFail,
  kFilter,
  kFirst,
  kFollowing,
  kFor,
  kForeign,
  kFrom,
  kGenerated,
  kGroup,
  kGroups,
  kHaving,
  kIf,
  kIgnore,
  kImmediate,
  kIn,
  kIndex,
  kIndexed,
  kInitially,
  kInsert,
  kInstead,
  kIntersect,
  kInto,
  kIs,
  kIsnull,
  kJoin,
  kJoinKw,
  kKey,
  kLast,
  kLikeKw,
  kLimit,
  kMatch,
  kMaterialized,
  kNo,
  kNot,
  kNothing,
  kNotnull,
  kNull,
  kNulls,
  kOf,
  kOffset,
  kOn,
  kOr,
  kOrder,
  kOthers,
  kOver,
  kPartition,
  kPlan,
  kPragma,
  kPreceding,
  kPrimary,
  kQuery,
  kRaise,
  kRange,
  kRecursive,
  kReferences,
  kReindex,
  kRelease,
  kRename,
  kReplace,
  kRestrict,
  kReturning,
  kRollback,
  kRow,
  kRows,
  kSavepoint,
  kSelect,
  kSet,
  kTable,
  kTemp,
  kThen,
  kTies,
  kTo,
  kTransaction,
  kTrigger,
  kUnbounded,
  kUnion,
  kUnique,
  kUpdate,
  kUsing,
  kVacuum,
  kValues,
  kView,
  kVirtual,
  kWhen,
  kWhere,
  kWindow,
  kWith,
  kWithout,
};

// The token at the start of `z`, which ends at its first NUL (sqlite3GetToken):
// its length in bytes and, in *type, its code. At the NUL the length is 0
// and the type kIllegal.
std::size_t get_token(const unsigned char* z, Tk* type) noexcept;

// The keyword code of `word` (case-insensitive), or Tk::kId.
Tk keyword_code(std::string_view word) noexcept;

// SQLite's keywords, for the test that compares them with
// sqlite3_keyword_name().
std::size_t keyword_count() noexcept;
std::string_view keyword_name(std::size_t i) noexcept;

// sqlite3IsIdChar: letters, digits, '_', '$' and bytes of 0x80 and above.
bool is_id_char(unsigned char c) noexcept;

// A keyword that SQLite's grammar lets stand for a name where the keyword
// itself does not fit (%fallback ID in parse.y).
bool falls_back_to_id(Tk type) noexcept;

}  // namespace sql
}  // namespace sqlite_mt

#endif  // SQLITE_MT_SQL_LEXER_H
