#include "portable-asm.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <deque>
#include <istream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace {

using U64 = std::uint64_t;

constexpr std::string_view Runtime = R"C(
typedef __UINT64_TYPE__ U;
typedef __INT64_TYPE__ I;
typedef __UINTPTR_TYPE__ P;
typedef __INTPTR_TYPE__ S;
#define UNUSED __attribute__((unused))

typedef struct { unsigned c, o, z, s, p; } Flags;
static UNUSED U mask(unsigned w) { return ~(U)0 >> (64-w); }
static UNUSED U sign(unsigned w) { return (U)1 << (w-1); }
static UNUSED U get(U value, unsigned w, unsigned offset) { return (value >> offset) & mask(w); }
static UNUSED void put(U *reg, unsigned w, unsigned offset, U value) {
  if (w >= 32) *reg = value & mask(w);
  else *reg = (*reg & ~(mask(w) << offset)) | ((value & mask(w)) << offset);
}
static UNUSED U load(U address, unsigned w) {
  const unsigned char *p = (const unsigned char *)(P)address;
  U value = 0;
  for (unsigned i = 0; i < w/8; ++i) value |= (U)p[i] << (8*i);
  return value;
}
static UNUSED void store(U address, unsigned w, U value) {
  unsigned char *p = (unsigned char *)(P)address;
  for (unsigned i = 0; i < w/8; ++i) p[i] = (unsigned char)(value >> (8*i));
}
static UNUSED U extend(U v, unsigned w) { return (v ^ sign(w)) - sign(w); }
static UNUSED void status(Flags *f, U r, unsigned w) {
  f->z = r == 0; f->s = !!(r & sign(w)); f->p = !__builtin_parity((unsigned)r & 255);
}
static UNUSED U add(Flags *f, U a, U b, unsigned w, unsigned carry) {
  a &= mask(w); b &= mask(w);
  U sum = (a+b) & mask(w), r = (sum+carry) & mask(w);
  f->c = sum < a || r < sum;
  f->o = !!(~(a^b) & (a^r) & sign(w));
  status(f,r,w); return r;
}
static UNUSED U sub(Flags *f, U a, U b, unsigned w, unsigned borrow) {
  a &= mask(w); b &= mask(w);
  U r = (a-b-borrow) & mask(w);
  f->c = a < b || (borrow && a == b);
  f->o = !!((a^b) & (a^r) & sign(w));
  status(f,r,w); return r;
}
static UNUSED U logic(Flags *f, U value, unsigned w) {
  U r = value & mask(w); f->c = f->o = 0; status(f,r,w); return r;
}
static UNUSED U shift(Flags *f, U a, U amount, unsigned w, unsigned kind) {
  unsigned n = amount & (w == 64 ? 63 : 31);
  if (!n) return a;
  U r = 0;
  unsigned negative = !!(a & sign(w));
  f->c = n <= w && ((a >> (kind == 0 ? w-n : n-1)) & 1);
  if (kind == 0 && n < w) r = (a << n) & mask(w);
  if (kind != 0 && n < w) r = a >> n;
  if (kind == 2 && negative) r |= n >= w ? mask(w) : mask(w) ^ mask(w-n);
  if (n == 1) f->o = kind == 0 ? !!(r & sign(w)) ^ f->c : kind == 1 && negative;
  status(f,r,w); return r;
}
static UNUSED U armShift(U value, U amount, unsigned w, unsigned kind) {
  unsigned n=amount&(w-1);
  value &= mask(w);
  if (!n) return value;
  if (kind==0) return (value<<n)&mask(w);
  if (kind==1) return value>>n;
  if (kind==2) return (value>>n) | ((value&sign(w)) ? mask(w)^mask(w-n) : 0);
  return ((value>>n)|(value<<(w-n)))&mask(w);
}
static UNUSED U armSub(Flags *f,U a,U b,unsigned w,unsigned borrow) {
  U r=sub(f,a,b,w,borrow); f->c=!f->c; return r;
}
static UNUSED U armDiv(U a,U b,unsigned w,unsigned signedOp) {
  a &= mask(w); b &= mask(w);
  if (!b) return 0;
  if (!signedOp) return a/b;
  if (a==sign(w) && b==mask(w)) return a;
  return (U)((I)extend(a,w)/(I)extend(b,w));
}
static UNUSED U armCount(U v,unsigned w,unsigned signedOp) {
  v &= mask(w);
  if (signedOp && (v&sign(w))) v=(~v)&mask(w);
  return (v ? (U)__builtin_clzll(v)-(64-w) : w)-signedOp;
}
static UNUSED U multiply(Flags *f, U a, U b, unsigned w, unsigned signedOp, U *high) {
  a &= mask(w); b &= mask(w);
  U low = a*b, upper;
  if (w < 64) upper = low >> w;
  else {
    U a0=(unsigned)a, a1=a>>32, b0=(unsigned)b, b1=b>>32;
    U middle=a1*b0+(a0*b0>>32);
    U carry=(unsigned)middle + a0*b1;
    upper=a1*b1+(middle>>32)+(carry>>32);
  }
  if (signedOp) {
    if (a & sign(w)) upper -= b;
    if (b & sign(w)) upper -= a;
  }
  *high=upper & mask(w);
  low &= mask(w);
  f->c=f->o=*high != (signedOp && (low & sign(w)) ? mask(w) : 0);
  return low;
}
static UNUSED U divide(U high, U low, U divisor, unsigned w, unsigned signedOp, U *remainder) {
  U m = mask(w);
  unsigned negative = signedOp && (high & sign(w));
  unsigned negativeDivisor = signedOp && (divisor & sign(w));
  if (negative) { high = (0-high-(low != 0)) & m; low = (0-low) & m; }
  if (negativeDivisor) divisor = (0-divisor) & m;
  if (!divisor || high >= divisor) __builtin_trap();
  U q = 0;
  for (unsigned n = w; n; --n) {
    unsigned carry = !!(high & sign(w));
    high = ((high << 1) | ((low >> (n-1)) & 1)) & m;
    if (carry || high >= divisor) { high = (high-divisor) & m; q |= (U)1 << (n-1); }
  }
  unsigned negativeQuotient = negative != negativeDivisor;
  if (signedOp && q > sign(w) - !negativeQuotient) __builtin_trap();
  *remainder = negative ? (0-high) & m : high;
  return negativeQuotient ? (0-q) & m : q;
}

extern void _exit(int) __attribute__((noreturn));
#if defined(_WIN32)
extern int _read(int, void *, unsigned), _write(int, const void *, unsigned);
extern int _close(int), _getpid(void), _setmode(int, int), _get_errno(int *);
extern char *GetEnvironmentStringsA(void);
extern I _lseeki64(int, I, int);
static int systemError(void) { int e=0; _get_errno(&e); return e; }
#define READ _read
#define WRITE _write
#define CLOSE _close
#define SEEK _lseeki64
#define PID _getpid
typedef unsigned IOSize;
#else
extern char **environ;
extern S read(int, void *, P), write(int, const void *, P);
extern int close(int);
extern I lseek(int, I, int);
#if defined(__APPLE__)
extern int *__error(void);
static int systemError(void) { int e=*__error(); return e == 35 ? 11 : e; }
#else
extern int *__errno_location(void);
static int systemError(void) { return *__errno_location(); }
#endif
#if defined(__wasi__)
static int getpid(void) { return 1; }
#else
extern int getpid(void);
#endif
#define READ read
#define WRITE write
#define CLOSE close
#define SEEK lseek
#define PID getpid
typedef P IOSize;
#endif

static UNUSED U systemCall(U number, U a, U b, U c) {
  I value;
  IOSize size = c > 0x7ffff000u ? 0x7ffff000u : (IOSize)c;
  switch (number) {
  case 0: value = READ((int)a, (void *)(P)b, size); break;
  case 1: value = WRITE((int)a, (const void *)(P)b, size); break;
  case 3: value = CLOSE((int)a); break;
  case 8: value = SEEK((int)a, (I)b, (int)c); break;
  case 39: return PID();
  case 60: case 231: _exit((int)a);
  default: return (U)-38;
  }
  return value == -1 ? (U)-(I)systemError() : (U)value;
}
static UNUSED U linuxArmCall(U number,U a,U b,U c) {
  switch (number) {
  case 57: return systemCall(3,a,b,c);
  case 62: return systemCall(8,a,b,c);
  case 63: return systemCall(0,a,b,c);
  case 64: return systemCall(1,a,b,c);
  case 93: case 94: return systemCall(60,a,b,c);
  case 172: return systemCall(39,a,b,c);
  default: return (U)-38;
  }
}
static UNUSED U darwinSystemCall(Flags *f, U number, U a, U b, U c) {
  U linuxNumber;
  switch (number) {
  case 0x2000001: linuxNumber=60; break;
  case 0x2000003: linuxNumber=0; break;
  case 0x2000004: linuxNumber=1; break;
  case 0x2000006: linuxNumber=3; break;
  case 0x2000014: linuxNumber=39; break;
  case 0x20000c7: linuxNumber=8; break;
  default: f->c=1; return 78;
  }
  U result=systemCall(linuxNumber,a,b,c);
  f->c=(I)result<0;
  if (!f->c) return result;
  U error=0-result;
  return error==11 ? 35 : error==38 ? 78 : error==75 ? 84 : error==95 ? 45 : error;
}
static UNUSED U windowsCall(unsigned api,U a,U b,U c,U d,U e,unsigned *error) {
  switch (api) {
  case 0: _exit((int)a);
  case 1:
    switch ((unsigned)a) {
    case (unsigned)-10: return 1;
    case (unsigned)-11: return 2;
    case (unsigned)-12: return 3;
    default: *error=87; return ~(U)0;
    }
  case 2: case 3: {
    if (d) store(d,32,0);
    if (e || !d || (!b && (unsigned)c)) { *error=87; return 0; }
    if (a<1 || a>3) { *error=6; return 0; }
    U count=systemCall(api==2 ? 0 : 1,a-1,b,(unsigned)c);
    if ((I)count<0) { *error=(I)count==-9 ? 6 : (I)count==-32 ? 109 : 31; return 0; }
    store(d,32,count);
    return 1;
  }
  case 4: return systemCall(39,0,0,0);
  case 5:
    if (a<1 || a>3 || systemCall(3,a-1,0,0)) { *error=6; return 0; }
    return 1;
  case 6: return *error;
  case 7: *error=(unsigned)a; return 0;
  case 8: {
    if (!a) return 0;
    const char *p=(const char *)(P)a, *start=p;
    while (*p) ++p;
    return (unsigned)(p-start);
  }
  case 9: {
    if (!a) return (U)-1;
    const char *text=(const char *)(P)a, *end=text;
    while (*end) ++end;
    const char newline='\n';
    U written=systemCall(1,1,a,(U)(end-text));
    U terminated=systemCall(1,1,(P)&newline,1);
    return (I)written<0 || terminated!=1 ? (U)-1 : 0;
  }
  case 10: {
    const unsigned char ch=(unsigned char)a;
    return systemCall(1,1,(P)&ch,1)==1 ? ch : (U)-1;
  }
  case 11: {
    const char *text=(const char *)(P)a, *end=text;
    if (!text) return 0;
    while (*end) ++end;
    return (U)(end-text);
  }
  case 12: case 13: {
    U count=systemCall(api==12 ? 0 : 1,(unsigned)a,b,(unsigned)c);
    return (I)count<0 ? (U)-1 : count;
  }
  default: *error=120; return 0;
  }
}
)C";

std::string_view trim(std::string_view value) {
  const auto start = value.find_first_not_of(" \t\r\n");
  if (start == std::string_view::npos)
    return {};
  return value.substr(start, value.find_last_not_of(" \t\r\n") - start + 1);
}

std::string_view unquoteArmName(std::string_view name) {
  if (name.size() >= 2 && name.front() == '|' && name.back() == '|')
    return name.substr(1, name.size() - 2);
  return name;
}

bool symbol(std::string_view value) {
  return !value.empty() && value.find_first_not_of(
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.$") == std::string_view::npos;
}

std::optional<U64> number(std::string_view value) {
  value = trim(value);
  const bool negative = value.starts_with('-');
  if (negative || value.starts_with('+'))
    value.remove_prefix(1);
  int base = 10;
  if (value.starts_with("0x") || value.starts_with("0X")) {
    base = 16;
    value.remove_prefix(2);
  } else if (value.starts_with("0b") || value.starts_with("0B")) {
    base = 2;
    value.remove_prefix(2);
  } else if (value.size() > 1 && (value.ends_with('h') || value.ends_with('H')) &&
             value.front() >= '0' && value.front() <= '9') {
    base = 16;
    value.remove_suffix(1);
  }
  if (value.empty()) return std::nullopt;
  U64 result = 0;
  const auto end = value.data() + value.size();
  const auto parsed = std::from_chars(value.data(), end, result, base);
  if (parsed.ec != std::errc{} || parsed.ptr != end)
    return std::nullopt;
  return negative ? -result : result;
}

std::string literal(U64 value) { return std::to_string(value) + "ULL"; }
std::string regName(unsigned index) { return "r[" + std::to_string(index) + "]"; }
std::string lowercase(std::string_view text) {
  std::string value(text);
  for (char &ch : value)
    if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
  return value;
}

struct Reg { unsigned Index, Width, Offset = 0; };

std::optional<Reg> armReg(std::string_view text) {
  const auto name = lowercase(text);
  if (name == "sp" || name == "wsp") return Reg{31, name == "sp" ? 64u : 32u};
  if (name == "xzr" || name == "wzr") return Reg{32, name == "xzr" ? 64u : 32u};
  if (name == "fp" || name == "lr") return Reg{name == "fp" ? 29u : 30u,64};
  if (name.size() < 2 || name.size() > 3 || (name[0] != 'x' && name[0] != 'w')) return std::nullopt;
  unsigned index = 0;
  const auto begin = name.data()+1, end = name.data()+name.size();
  const auto result = std::from_chars(begin,end,index);
  if (result.ec != std::errc{} || result.ptr != end || index > 30) return std::nullopt;
  return Reg{index,name[0] == 'x' ? 64u : 32u};
}

std::optional<Reg> reg(std::string_view name) {
  constexpr std::array names64{"rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
      "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"};
  constexpr std::array names32{"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi",
      "r8d", "r9d", "r10d", "r11d", "r12d", "r13d", "r14d", "r15d"};
  constexpr std::array names16{"ax", "cx", "dx", "bx", "sp", "bp", "si", "di",
      "r8w", "r9w", "r10w", "r11w", "r12w", "r13w", "r14w", "r15w"};
  constexpr std::array names8{"al", "cl", "dl", "bl", "spl", "bpl", "sil", "dil",
      "r8b", "r9b", "r10b", "r11b", "r12b", "r13b", "r14b", "r15b"};
  constexpr std::array namesHigh{"ah", "ch", "dh", "bh"};
  const std::string lower = lowercase(name);
  const auto lookup = [&](const auto &names, unsigned width, unsigned offset = 0)
      -> std::optional<Reg> {
    const auto it = std::ranges::find(names, lower);
    if (it == names.end())
      return std::nullopt;
    return Reg{static_cast<unsigned>(it - names.begin()), width, offset};
  };
  for (auto candidate : {lookup(names64, 64), lookup(names32, 32), lookup(names16, 16),
                         lookup(names8, 8), lookup(namesHigh, 8, 8)})
    if (candidate)
      return candidate;
  return std::nullopt;
}

struct Operand {
  std::optional<Reg> Register;
  std::string Value;
  unsigned Width = 0;
  bool Memory = false;
  std::string read(unsigned width) const {
    if (Register && Register->Index == 32) return "0ULL";
    if (Register)
      return "get(" + regName(Register->Index) + ',' + std::to_string(Register->Width) + ',' +
             std::to_string(Register->Offset) + ')';
    if (Memory)
      return "load(" + Value + ',' + std::to_string(width) + ')';
    return Value;
  }
  void write(std::ostream &out, unsigned width, std::string_view expression) const {
    if (Register && Register->Index == 32)
      out << "(void)(" << expression << ");\n";
    else if (Register)
      out << "put(&" << regName(Register->Index) << ',' << Register->Width << ',' <<
          Register->Offset << ',' << expression << ");\n";
    else if (Memory)
      out << "store(" << Value << ',' << width << ',' << expression << ");\n";
    else
      throw std::runtime_error("expected a register or memory destination");
  }
};

enum Section { Text, Data, ReadOnly, Bss };
struct Position { Section Part; U64 Offset; };
struct Instruction { std::size_t Line; std::string Op; std::vector<std::string> Args; };
struct DataValue { std::size_t Line; Position At; unsigned Width; std::string Expr; };
struct LocalLabel { std::size_t Line; Position At; };

std::string_view stripComment(std::string_view value, bool arm) {
  char quoted = 0;
  for (std::size_t index = 0; index < value.size(); ++index) {
    if (value[index] == '\\' && quoted && index + 1 < value.size()) {
      ++index;
    } else if ((!quoted && (value[index] == '"' || value[index] == '\'')) || value[index] == quoted) {
      quoted = quoted ? 0 : value[index];
    } else if (!quoted && ((!arm && value[index] == '#') || value[index] == ';' ||
                           value.substr(index).starts_with("//"))) {
      return value.substr(0, index);
    }
  }
  return value;
}

std::vector<std::string> splitOperands(std::string_view value) {
  std::vector<std::string> result;
  if (trim(value).empty())
    return result;
  char quoted = 0;
  unsigned parentheses = 0;
  unsigned brackets = 0;
  std::size_t begin = 0;
  for (std::size_t index = 0; index < value.size(); ++index) {
    if (value[index] == '\\' && quoted && index + 1 < value.size())
      ++index;
    else if ((!quoted && (value[index] == '"' || value[index] == '\'')) || value[index] == quoted)
      quoted = quoted ? 0 : value[index];
    else if (!quoted && value[index] == '(') ++parentheses;
    else if (!quoted && value[index] == ')') {
      if (!parentheses) throw std::runtime_error("unexpected ')'");
      --parentheses;
    } else if (!quoted && value[index] == '[') ++brackets;
    else if (!quoted && value[index] == ']') {
      if (!brackets) throw std::runtime_error("unexpected ']'");
      --brackets;
    } else if (!quoted && !parentheses && !brackets && value[index] == ',') {
      result.emplace_back(trim(value.substr(begin, index - begin)));
      begin = index + 1;
    }
  }
  if (quoted || parentheses || brackets)
    throw std::runtime_error("unterminated string or address");
  result.emplace_back(trim(value.substr(begin)));
  return result;
}

unsigned attWidth(char suffix) {
  switch (suffix) {
  case 'b': return 8;
  case 'w': return 16;
  case 'l': return 32;
  case 'q': return 64;
  default: return 0;
  }
}

std::string attOperand(std::string_view value, unsigned width, bool control) {
  if (value.empty()) throw std::runtime_error("empty operand");
  if (value.starts_with('$')) return "offset " + std::string(value.substr(1));
  if (value.starts_with('%')) return std::string(value.substr(1));
  if (control && !value.starts_with('*')) return std::string(value);
  if (value.starts_with('*')) {
    value.remove_prefix(1);
    if (value.starts_with('%')) return std::string(value.substr(1));
  }
  std::string address;
  const auto open = value.find('(');
  if (open == std::string_view::npos) address = value;
  else {
    if (!value.ends_with(')')) throw std::runtime_error("invalid AT&T memory operand");
    auto fields = splitOperands(value.substr(open+1, value.size()-open-2));
    fields.resize(std::max<std::size_t>(2,fields.size()));
    if (fields.size() > 3 || (fields.size() == 3 && fields[1].empty()))
      throw std::runtime_error("invalid AT&T base, index, or scale");
    for (std::size_t index = 0; index < 2; ++index) {
      if (fields[index].empty()) continue;
      if (!fields[index].starts_with('%')) throw std::runtime_error("expected an AT&T address register");
      if (!address.empty()) address += '+';
      address += fields[index].substr(1);
      if (index == 1 && fields.size() == 3) address += '*' + fields[2];
    }
    const auto displacement = trim(value.substr(0,open));
    if (!displacement.empty()) {
      if (!address.empty() && !displacement.starts_with('-')) address += '+';
      address += displacement;
    }
  }
  const char *prefix = width == 8 ? "byte ptr " : width == 16 ? "word ptr " :
                       width == 32 ? "dword ptr " : width == 64 ? "qword ptr " : "";
  return prefix + ('[' + address + ']');
}

void normalizeAtt(Instruction &inst) {
  constexpr std::array roots{"mov", "lea", "xchg", "add", "adc", "sub", "sbb", "cmp", "and", "or",
      "xor", "test", "inc", "dec", "neg", "not", "shl", "sal", "shr", "sar", "mul", "imul", "div",
      "idiv", "push", "pop", "call", "jmp", "ret", "nop", "leave"};
  static const std::unordered_map<std::string, std::string> aliases{
      {"cltd","cdq"},{"cqto","cqo"},{"cwtl","cwde"},{"cltq","cdqe"},{"cbtw","cbw"},{"cwtd","cwd"}};
  unsigned width = 0, sourceWidth = 0;
  const std::string_view op(inst.Op);
  const auto root = op.substr(0,op.size()-1);
  if (const auto replacement = aliases.find(inst.Op); replacement != aliases.end()) inst.Op = replacement->second;
  else if (op.size() == 6 && (op.starts_with("movz") || op.starts_with("movs")) &&
      attWidth(op[4]) && attWidth(op[5])) {
    sourceWidth = attWidth(op[4]);
    width = attWidth(op[5]);
    inst.Op = op[3] == 'z' ? "movzx" : "movsx";
  } else if (attWidth(op.back()) && (std::ranges::find(roots, root) != roots.end() ||
                                    (root.starts_with("cmov") && root.size() > 4))) {
    width = attWidth(op.back());
    inst.Op.pop_back();
  }
  if (inst.Op == "nop") { inst.Args.clear(); return; }
  const bool control = inst.Op == "call" || inst.Op.starts_with('j');
  for (std::size_t index = 0; index < inst.Args.size(); ++index)
    inst.Args[index] = attOperand(inst.Args[index], index == 0 && sourceWidth ? sourceWidth : width, control);
  std::ranges::reverse(inst.Args);
}

void appendString(std::vector<unsigned char> &bytes, std::string_view value) {
  if (value.size() < 2 || value.front() != '"' || value.back() != '"')
    throw std::runtime_error("expected a quoted string");
  value = value.substr(1, value.size() - 2);
  for (std::size_t index = 0; index < value.size(); ++index) {
    unsigned char ch = value[index];
    if (ch == '\\') {
      if (++index == value.size())
        throw std::runtime_error("incomplete string escape");
      ch = value[index];
      if (ch >= '0' && ch <= '7') {
        unsigned octal = ch - '0';
        for (int extra = 0; extra < 2 && index + 1 < value.size() &&
            value[index+1] >= '0' && value[index+1] <= '7'; ++extra)
          octal = 8*octal + (value[++index] - '0');
        ch = static_cast<unsigned char>(octal);
      } else {
        constexpr std::string_view codes = "abfnrtv\\\"";
        constexpr std::string_view bytesForCodes = "\a\b\f\n\r\t\v\\\"";
        const auto code = codes.find(static_cast<char>(ch));
        if (code == std::string_view::npos)
          throw std::runtime_error("unsupported string escape");
        ch = bytesForCodes[code];
      }
    } else if (ch == '"') {
      throw std::runtime_error("unexpected quote in string");
    }
    bytes.push_back(ch);
  }
}

class Lowering {
public:
  Lowering(const AssemblySource &configuration, std::string_view filename)
      : Source(configuration), Filename(filename) {}
  std::string compile(std::istream &input);
  std::size_t Line = 0;

private:
  AssemblySource Source;
  std::string_view Filename;
  Section Part = Text;
  std::array<std::vector<unsigned char>, 4> Bytes;
  U64 BssSize = 0;
  std::vector<Instruction> Code;
  std::vector<DataValue> DataValues;
  std::unordered_map<std::string, Position> Labels;
  std::unordered_map<std::string, std::deque<LocalLabel>> LocalLabels;
  std::vector<Position *> PendingTextLabels;
  std::unordered_map<std::string, U64> Constants;
  std::unordered_map<std::string, std::pair<U64,U64>> DataSizes;
  bool Indirect = false;
  std::optional<bool> IntelSyntax;
  std::string EntryHint;
  std::optional<U64> ArmAsmEntry;

  bool arm() const { return Source.ISA == AssemblyISA::AArch64; }
  bool windows() const { return Source.OS == AssemblyOS::Windows; }
  bool masm() const { return Source.Syntax == AssemblySyntax::MASM; }
  bool armasm() const { return Source.Syntax == AssemblySyntax::ARMASM; }
  std::optional<Reg> sourceReg(std::string_view text) const {
    return arm() ? armReg(text) : reg(text);
  }

  U64 offset() const {
    if (Part == Text) return Code.size() + 1;
    return Part == Bss ? BssSize : Bytes[Part].size();
  }
  void selectSection(Section section) {
    PendingTextLabels.clear();
    Part = section;
  }
  void parseLine(std::string_view line);
  bool masmDirective(std::string_view line);
  bool armasmDirective(std::string_view &line, bool columnLabel);
  void directive(std::string_view name, std::string_view args);
  std::optional<Position> label(std::string_view name) const;
  U64 constant(std::string_view expression, Position here) const;
  std::string expression(std::string_view text, bool address) const;
  Operand operand(std::string_view text) const;
  void instruction(std::ostream &out, const Instruction &inst, std::size_t pc);
  void armInstruction(std::ostream &out, const Instruction &inst, std::size_t pc);
  std::string armValue(std::string_view text) const;
  std::string armModifier(std::string_view value, std::string_view modifier, unsigned width) const;
  void armMemory(std::ostream &out, const Instruction &inst);
  void winCall(std::ostream &out, std::string_view api) const;
  void jump(std::ostream &out, std::string_view target, std::size_t returnAddress = 0);
};

constexpr U64 WinImportBase = 0xffff000000000000ULL;
constexpr std::array WinImports{"exitprocess", "getstdhandle", "readfile", "writefile",
    "getcurrentprocessid", "closehandle", "getlasterror", "setlasterror", "lstrlena",
    "puts", "putchar", "strlen", "_read", "_write"};

std::optional<unsigned> winImport(std::string_view name) {
  auto lower = lowercase(trim(name));
  std::string_view symbol(lower);
  if (symbol.starts_with("__imp_")) symbol.remove_prefix(6);
  if (symbol == "exit" || symbol == "_exit") return 0;
  if (symbol == "readconsolea") return 2;
  if (symbol == "writeconsolea") return 3;
  const auto found = std::ranges::find(WinImports,symbol);
  if (found == WinImports.end()) return std::nullopt;
  return static_cast<unsigned>(found-WinImports.begin());
}

void Lowering::winCall(std::ostream &out, std::string_view api) const {
  const auto prefix = "r[0]=windowsCall(" + std::string(api);
  if (arm()) out << prefix << ",r[0],r[1],r[2],r[3],r[4],&lastError);\n";
  else out << prefix << ",r[1],r[2],r[8],r[9],"
      "((" << api << ")==2 || (" << api << ")==3) ? load(r[4]+32,64) : 0,&lastError);\n";
}

std::optional<Position> Lowering::label(std::string_view name) const {
  if (armasm()) name = unquoteArmName(name);
  if (const auto found = Labels.find(std::string(name)); found != Labels.end()) return found->second;
  if (name.size() < 2 || (name.back() != 'b' && name.back() != 'f')) return std::nullopt;
  const auto found = LocalLabels.find(std::string(name.substr(0,name.size()-1)));
  if (found == LocalLabels.end()) return std::nullopt;
  const auto &locations = found->second;
  const auto next = std::ranges::upper_bound(locations,Line,{},&LocalLabel::Line);
  if (name.back() == 'f' && next != locations.end()) return next->At;
  if (name.back() == 'b' && next != locations.begin()) return (next-1)->At;
  return std::nullopt;
}

U64 Lowering::constant(std::string_view expr, Position here) const {
  expr = trim(expr);
  if (const auto value = number(expr)) return *value;
  if (const auto it = Constants.find(std::string(expr)); it != Constants.end()) return it->second;
  const auto minus = expr.find('-');
  if (minus != std::string_view::npos) {
    const auto locate = [&](std::string_view name) {
      name = trim(name);
      if (name == ".") return here;
      if (const auto found = label(name)) return *found;
      throw std::runtime_error("unknown label '" + std::string(name) + "'");
    };
    const Position lhs = locate(expr.substr(0, minus)), rhs = locate(expr.substr(minus+1));
    if (lhs.Part != rhs.Part || lhs.Part == Text)
      throw std::runtime_error("label differences require labels in one data section");
    return lhs.Offset - rhs.Offset;
  }
  throw std::runtime_error("expected an integer constant, got '" + std::string(expr) + "'");
}

void Lowering::directive(std::string_view name, std::string_view args) {
  if (name == ".intel_syntax") {
    if (args != "noprefix")
      throw std::runtime_error("expected .intel_syntax noprefix");
    IntelSyntax = true;
    return;
  }
  if (name == ".att_syntax") {
    if (!args.empty() && args != "prefix") throw std::runtime_error("expected .att_syntax prefix");
    IntelSyntax = false;
    return;
  }
  if (name == ".global" || name == ".globl" || name == ".type" || name == ".size" ||
      name == ".file" || name == ".ident" || name == ".subsections_via_symbols" ||
      name == ".extern" || name == ".def" || name == ".scl" || name == ".endef" ||
      name.starts_with(".cfi_") || (windows() && name.starts_with(".seh_")) ||
      (arm() && (name == ".arch" || name == ".cpu" || name == ".arch_extension"))) return;
  if (name == ".section" || name == "section") {
    const auto parts = splitOperands(args);
    if (parts.empty()) throw std::runtime_error("expected a section name");
    const std::string_view segment(parts[0]);
    if (Source.OS == AssemblyOS::Darwin && parts.size() >= 2) {
      if (segment == "__TEXT" && parts[1] == "__text") { selectSection(Text); return; }
      if (segment == "__TEXT" && (parts[1] == "__const" || parts[1] == "__cstring")) {
        selectSection(ReadOnly);
        return;
      }
      if (segment == "__DATA" && parts[1] == "__data") { selectSection(Data); return; }
      if (segment == "__DATA" && parts[1] == "__bss") { selectSection(Bss); return; }
    }
    name = args.substr(0,args.find_first_of(", \t"));
  }
  if (name == ".text" || name.starts_with(".text.")) { selectSection(Text); return; }
  if (name == ".rodata" || name.starts_with(".rodata.") || name == ".rdata" || name == ".const") { selectSection(ReadOnly); return; }
  if (name == ".data" || name.starts_with(".data.")) { selectSection(Data); return; }
  if (name == ".bss" || name.starts_with(".bss.") || name == ".data?") { selectSection(Bss); return; }
  if (name == ".note.GNU-stack") return;
  const auto values = splitOperands(args);
  if (name == ".equ" || name == ".set") {
    if (values.size() != 2 || !symbol(values[0]))
      throw std::runtime_error("expected a constant name and value");
    Constants[values[0]] = constant(values[1], {Part, offset()});
    return;
  }
  if (name == ".align" || name == ".balign" || name == ".p2align" ||
      name == ".zero" || name == ".space") {
    if (values.empty() || values.size() > 2)
      throw std::runtime_error("expected a size and optional fill byte");
    U64 size = constant(values[0], {Part, offset()});
    if (name == ".p2align") {
      if (size >= 63) throw std::runtime_error("alignment is out of range");
      size = U64{1} << size;
    }
    if (name != ".zero" && name != ".space") {
      if (!size || (size & (size-1))) throw std::runtime_error("alignment must be a power of two");
      if (Part == Text) return;
      size = (-offset()) & (size-1);
    }
    const U64 fill = values.size() == 2 ? constant(values[1], {Part, offset()}) : 0;
    if (Part == Text || (Part == Bss && fill))
      throw std::runtime_error("cannot allocate these bytes in this section");
    if (size > Bytes[Data].max_size() - offset() || fill > 255)
      throw std::runtime_error("data allocation is out of range");
    if (Part == Bss) BssSize += size;
    else Bytes[Part].resize(Bytes[Part].size() + static_cast<std::size_t>(size),
                            static_cast<unsigned char>(fill));
    return;
  }
  if (Part != Bss && (name == ".ascii" || name == ".asciz" || name == ".string")) {
    if (values.empty()) throw std::runtime_error("expected a string literal");
    const Section section = Part == Text ? ReadOnly : Part;
    auto &bytes = Bytes[section];
    // Lift inline strings into data so their labels resolve to bytes, not instruction indices.
    for (Position *label : PendingTextLabels)
      *label = {section, bytes.size()};
    PendingTextLabels.clear();
    for (const auto &value : values) {
      appendString(bytes, value);
      if (name != ".ascii") bytes.push_back(0);
    }
    return;
  }
  const unsigned width = name == ".byte" ? 1 :
      (name == ".short" || name == ".hword" || (name == ".word" && !arm())) ? 2 :
      (name == ".long" || name == ".int" || name == ".word") ? 4 :
      (name == ".quad" || (arm() && name == ".xword")) ? 8 : 0;
  if (Part != Text && Part != Bss && width && !values.empty()) {
    for (const auto &value : values) {
      DataValues.push_back({Line, {Part, offset()}, width, value});
      Bytes[Part].resize(Bytes[Part].size() + width);
    }
    return;
  }
  throw std::runtime_error("unsupported directive '" + std::string(name) + "' in portable assembly");
}

bool Lowering::masmDirective(std::string_view line) {
  const auto space = line.find_first_of(" \t");
  const auto name = line.substr(0, space);
  const auto args = space == std::string_view::npos ? std::string_view{} : trim(line.substr(space));
  const auto op = lowercase(name);
  if (op == ".code") { selectSection(Text); return true; }
  if (op == ".data") { selectSection(Data); return true; }
  if (op == ".data?") { selectSection(Bss); return true; }
  if (op == ".const") { selectSection(ReadOnly); return true; }
  if (op == "public" || op == "extern" || op == "extrn" || op == "externdef" ||
      op == "includelib" || op == "option" || op == ".x64" || op == ".endprolog" ||
      op == ".allocstack" || op == ".pushreg" || op == ".savereg" || op == ".setframe") return true;
  if (op == "end") { EntryHint = args; return true; }
  if (op == "align") { directive(".balign",args); return true; }
  const auto split = args.find_first_of(" \t");
  const auto second = lowercase(args.substr(0,split));
  const auto tail = split == std::string_view::npos ? std::string_view{} : trim(args.substr(split));
  if (second == "proc" || second == "label") {
    if (!symbol(name) || !Labels.emplace(std::string(name),Position{Part,offset()}).second)
      throw std::runtime_error("invalid or duplicate MASM label '" + std::string(name) + "'");
    return true;
  }
  if (second == "endp") return true;
  if (second == "equ") {
    std::string value(tail);
    if (value.starts_with('$')) value.front() = '.';
    directive(".equ",std::string(name)+','+value);
    return true;
  }
  const unsigned width = (second == "db" || second == "byte") ? 1 :
      (second == "dw" || second == "word") ? 2 : (second == "dd" || second == "dword") ? 4 :
      (second == "dq" || second == "qword") ? 8 : 0;
  if (!width || Part == Text) return false;
  if (!symbol(name) || !Labels.emplace(std::string(name),Position{Part,offset()}).second)
    throw std::runtime_error("invalid MASM data declaration '" + std::string(name) + "'");
  const U64 start = offset();
  for (const auto &item : splitOperands(tail)) {
    const auto value = trim(item);
    if (value.empty()) throw std::runtime_error("empty MASM data initializer");
    if (width == 1 && value.size() >= 2 && (value.front() == '\'' || value.front() == '"') &&
        value.back() == value.front() && Part != Bss) {
      const auto contents = value.substr(1,value.size()-2);
      for (std::size_t i=0; i<contents.size(); ++i) {
        if (contents[i] == value.front()) {
          if (i+1 == contents.size() || contents[i+1] != value.front())
            throw std::runtime_error("unescaped quote in MASM data");
          ++i;
        }
        Bytes[Part].push_back(static_cast<unsigned char>(contents[i]));
      }
    } else if (value == "?") {
      directive(".zero",std::to_string(width));
    } else if (const auto dup = lowercase(value).find("dup("); dup != std::string::npos && value.ends_with(')')) {
      const U64 count = constant(value.substr(0,dup),{Part,offset()});
      const auto initializer = trim(value.substr(dup+4,value.size()-dup-5));
      if (count > (~U64{0})/width || (initializer != "0" && initializer != "?"))
        throw std::runtime_error("portable MASM DUP supports zero and uninitialized data");
      directive(".zero",std::to_string(count*width));
    } else {
      if (Part == Bss) throw std::runtime_error("initialized data in an uninitialized MASM section");
      directive(width == 1 ? ".byte" : width == 2 ? ".short" : width == 4 ? ".long" : ".quad",value);
    }
  }
  DataSizes.emplace(name,std::pair{offset()-start,(offset()-start)/width});
  return true;
}

bool Lowering::armasmDirective(std::string_view &line, bool columnLabel) {
  const auto firstWord = [](std::string_view &text) {
    const auto end = text.find_first_of(" \t");
    const auto word = text.substr(0, end);
    text = end == std::string_view::npos ? std::string_view{} : trim(text.substr(end));
    return word;
  };
  auto args = line;
  const auto first = firstWord(args);
  auto op = lowercase(first);
  if (op == "area") {
    const auto fields = splitOperands(args);
    if (fields.empty() || !symbol(unquoteArmName(fields.front())))
      throw std::runtime_error("AREA requires a section name");
    bool code = false, readonly = false, noinit = false;
    U64 alignment = 1;
    for (std::size_t i = 1; i < fields.size(); ++i) {
      const auto attribute = lowercase(fields[i]);
      if (attribute == "code") code = true;
      else if (attribute == "readonly") readonly = true;
      else if (attribute == "noinit") noinit = true;
      else if (attribute == "data" || attribute == "readwrite" || attribute == "arm64") continue;
      else if (attribute.starts_with("align=")) {
        const auto power = number(std::string_view(attribute).substr(6));
        if (!power || *power > 4)
          throw std::runtime_error("portable ARMASM supports alignment up to 16 bytes");
        alignment = U64{1} << *power;
      }
      else throw std::runtime_error("unsupported ARMASM AREA attribute '" + fields[i] + "'");
    }
    selectSection(code ? Text : noinit ? Bss : readonly ? ReadOnly : Data);
    if (alignment > 1) directive(".balign", std::to_string(alignment));
    return true;
  }
  if (op == "export" || op == "global" || op == "import" || op == "extern" ||
      op == "end" || op == "endp" || op == "endfunc") return true;
  if (op == "entry") {
    if (Part != Text || ArmAsmEntry || !args.empty())
      throw std::runtime_error("ENTRY must appear once in a code area without operands");
    ArmAsmEntry = offset();
    return true;
  }
  if (op == "align") {
    const auto bytes = args.empty() ? U64{4} : constant(args, {Part, offset()});
    if (bytes > 16) throw std::runtime_error("portable ARMASM supports alignment up to 16 bytes");
    directive(".balign", std::to_string(bytes));
    return true;
  }
  std::string_view name;
  auto operands = args;
  if (columnLabel && !first.starts_with('.')) {
    name = unquoteArmName(first.ends_with(':') ? first.substr(0, first.size() - 1) : first);
    op = lowercase(firstWord(operands));
  }
  if (op == "equ") {
    directive(".equ", std::string(name) + ',' + std::string(operands));
    return true;
  }
  if (op == "endp" || op == "endfunc") return true;
  const bool unaligned = op == "dcwu" || op == "dcdu" || op == "dcqu";
  const unsigned width = op == "dcb" ? 1 : op == "dcw" || op == "dcwu" ? 2 :
                         op == "dcd" || op == "dcdu" ? 4 : op == "dcq" || op == "dcqu" ? 8 : 0;
  if (width > 1 && !unaligned) directive(".balign", std::to_string(width));
  if (!name.empty() && (!symbol(name) || !Labels.emplace(std::string(name), Position{Part, offset()}).second))
    throw std::runtime_error("invalid or duplicate ARMASM label '" + std::string(name) + "'");
  if (width) {
    if (operands.empty()) throw std::runtime_error("expected an ARMASM data initializer");
    for (const auto &value : splitOperands(operands)) {
      const auto data = width == 1 ? (value.starts_with('"') ? ".ascii" : ".byte") :
                        width == 2 ? ".short" : width == 4 ? ".long" : ".quad";
      directive(data, value);
    }
    return true;
  }
  if (op == "space") {
    directive(".space", operands);
    return true;
  }
  if (!name.empty()) line = args;
  return op.empty() || op == "proc" || op == "function";
}

void Lowering::parseLine(std::string_view line) {
  const bool columnLabel = !line.empty() && line.find_first_of(" \t") != 0;
  line = trim(stripComment(line,arm()));
  if (masm() && masmDirective(line)) return;
  if (armasm() && armasmDirective(line, columnLabel)) return;
  while (!line.empty()) {
    const auto colon = line.find(':');
    const auto space = line.find_first_of(" \t");
    if (colon == std::string_view::npos || (space != std::string_view::npos && space < colon)) break;
    const auto name = line.substr(0, colon);
    const Position position{Part,offset()};
    Position *label;
    if (!name.empty() && name.find_first_not_of("0123456789") == std::string_view::npos) {
      label = &LocalLabels[std::string(name)].emplace_back(LocalLabel{Line, position}).At;
    } else {
      if (!symbol(name))
        throw std::runtime_error("invalid label '" + std::string(name) + "'");
      const auto [location, inserted] = Labels.emplace(std::string(name), position);
      if (!inserted)
        throw std::runtime_error("duplicate label '" + std::string(name) + "'");
      label = &location->second;
    }
    if (Part == Text) PendingTextLabels.push_back(label);
    line = trim(line.substr(colon+1));
  }
  if (line.empty()) return;
  const auto space = line.find_first_of(" \t");
  const auto op = line.substr(0, space);
  const auto args = space == std::string_view::npos ? std::string_view{} : trim(line.substr(space));
  if (op.starts_with('.') || op == "section") directive(op, args);
  else if (Part == Text) {
    PendingTextLabels.clear();
    Instruction inst{Line, lowercase(op), splitOperands(args)};
    if (!arm() && !IntelSyntax.value_or(args.find_first_of("%$") == std::string_view::npos)) normalizeAtt(inst);
    Code.push_back(std::move(inst));
  }
  else throw std::runtime_error("expected a data directive");
}

std::string Lowering::expression(std::string_view text, bool address) const {
  text = trim(text);
  if (const auto value = number(text)) return literal(*value);
  std::string result = "((U)0";
  while (!text.empty()) {
    char op = '+';
    if (text.front() == '+' || text.front() == '-') { op = text.front(); text.remove_prefix(1); }
    const auto end = text.find_first_of("+-");
    auto term = trim(text.substr(0, end));
    if (armasm()) term = unquoteArmName(term);
    text = end == std::string_view::npos ? std::string_view{} : text.substr(end);
    result += op;
    if (const auto value = number(term)) { result += literal(*value); continue; }
    const auto star = term.find('*');
    const auto base = trim(term.substr(0, star));
    if (const auto r = sourceReg(base); address && r && r->Width == 64 && r->Index != 32) {
      result += regName(r->Index);
      if (star != std::string_view::npos) {
        const auto scale = number(term.substr(star+1));
        if (scale != 1 && scale != 2 && scale != 4 && scale != 8)
          throw std::runtime_error("address scale must be 1, 2, 4, or 8");
        result += '*' + literal(*scale);
      }
      continue;
    }
    if (address && term == "rip") { result += '0'; continue; }
    if (const auto it = Constants.find(std::string(term)); it != Constants.end()) {
      result += literal(it->second);
      continue;
    }
    if (const auto found = label(term)) {
      if (found->Part == Text) result += literal(found->Offset);
      else result += "(U)(P)(section" + std::to_string(found->Part) + '+' + literal(found->Offset) + ')';
      continue;
    }
    if (windows()) {
      if (const auto imported = winImport(term)) {
        if (term.starts_with("__imp_"))
          result += "(U)(P)(winIat+" + std::to_string(*imported*8) + ')';
        else result += literal(WinImportBase + *imported);
        continue;
      }
    }
    throw std::runtime_error("unknown or unsupported operand '" + std::string(term) + "'");
  }
  return result + ')';
}

Operand Lowering::operand(std::string_view text) const {
  text = trim(text);
  if (text.empty()) throw std::runtime_error("empty operand");
  if (const auto r = sourceReg(text)) return {r, {}, r->Width};
  const auto folded = masm() ? lowercase(text) : std::string(text);
  if (folded.starts_with("offset ")) return {{}, expression(text.substr(7), false)};
  if (masm() && (folded.starts_with("lengthof ") || folded.starts_with("sizeof "))) {
    const auto end = text.find(' ');
    const auto found = DataSizes.find(std::string(trim(text.substr(end))));
    if (found != DataSizes.end())
      return {{},literal(folded.starts_with("sizeof ") ? found->second.first : found->second.second)};
    throw std::runtime_error("unknown MASM data name in '" + std::string(text) + "'");
  }
  constexpr std::array sizes{std::pair{"byte ptr ", 8u}, std::pair{"word ptr ", 16u},
      std::pair{"dword ptr ", 32u}, std::pair{"qword ptr ", 64u}};
  unsigned width = 0;
  for (const auto &[name, bits] : sizes)
    if (folded.starts_with(name)) { text = trim(text.substr(std::string_view(name).size())); width = bits; break; }
  if (text.starts_with('[') && text.ends_with(']')) {
    auto inner = trim(text.substr(1, text.size()-2));
    if (inner.starts_with("rel ")) inner = trim(inner.substr(4));
    if (inner.empty() || inner == "rip") throw std::runtime_error("expected an address expression");
    return {{}, expression(inner, true), width, true};
  }
  if (width) throw std::runtime_error("expected a bracketed memory operand");
  if (const auto found = label(text); found && found->Part != Text)
    return {{}, expression(text, true), 0, true};
  return {{}, expression(text, false)};
}

void Lowering::jump(std::ostream &out, std::string_view target, std::size_t returnAddress) {
  const auto found = label(target);
  const bool direct = found && found->Part == Text;
  if (!direct) {
    const auto value = operand(target);
    if ((!value.Register && !value.Memory) || (value.Width && value.Width != 64))
      throw std::runtime_error("expected a code label or 64-bit indirect branch target");
    Indirect = true;
    out << "next=" << value.read(64) << ";\n";
  }
  if (returnAddress) out << "r[4]-=8; store(r[4],64," << returnAddress << ");\n";
  if (direct) out << "goto I" << found->Offset << ";\n";
  else out << "goto dispatch;\n";
}

void Lowering::instruction(std::ostream &out, const Instruction &inst, std::size_t pc) {
  const auto &op = inst.Op;
  const auto &args = inst.Args;
  const auto count = [&](std::size_t n) {
    if (args.size() != n) throw std::runtime_error(op + " expects " + std::to_string(n) + " operand(s)");
  };
  const auto one = [&] { count(1); return operand(args.front()); };
  const auto two = [&] { count(2); return std::array{operand(args[0]), operand(args[1])}; };
  const auto widthOf = [](const Operand &a, const Operand &b) {
    if (a.Width && b.Width && a.Width != b.Width) throw std::runtime_error("operand sizes do not match");
    const unsigned width = a.Width ? a.Width : b.Width;
    if (!width) throw std::runtime_error("cannot infer the operand size");
    return width;
  };
  out << 'I' << pc << ": UNUSED; {\n";
  if (op == "nop" || op == "endbr64") count(0);
  else if (op == "syscall") {
    count(0);
    out << "r[1]=" << pc+1 << "; r[11]=2 | f.c | (f.p<<2) | (f.z<<6) | (f.s<<7) | (f.o<<11);\n";
    if (Source.OS == AssemblyOS::Darwin)
      out << "r[0]=darwinSystemCall(&f,r[0],r[7],r[6],r[2]);\n";
    else if (!windows()) out << "r[0]=systemCall(r[0],r[7],r[6],r[2]);\n";
    else throw std::runtime_error("use a named Windows import instead of a Windows syscall number");
  } else if (op == "mov" || op == "movabs" || op == "lea" || op == "movzx" ||
             op == "movsx" || op == "movsxd" || op == "xchg") {
    auto [a, b] = two();
    if (op == "lea") {
      if (!a.Register || !b.Memory) throw std::runtime_error("lea requires a register and memory address");
      a.write(out, a.Width, b.Value);
    } else if (op == "movzx" || op == "movsx" || op == "movsxd") {
      if (op == "movsxd" && !b.Width) b.Width = 32;
      if (!a.Register || !b.Width || a.Width <= b.Width)
        throw std::runtime_error("extension requires a narrower sized source");
      const auto value = b.read(b.Width);
      a.write(out, a.Width, op == "movzx" ? value : "extend(" + value + ',' + std::to_string(b.Width) + ')');
    } else {
      const auto w = widthOf(a,b);
      if (op == "xchg") {
        if (a.Memory && b.Memory) throw std::runtime_error("xchg requires a register operand");
        if (b.Memory) { out << "U address=" << b.Value << ";\n"; b.Value = "address"; }
        out << "U saved=" << a.read(w) << ";\n";
      }
      a.write(out, w, b.read(w));
      if (op == "xchg") b.write(out, w, "saved");
    }
  } else if (op == "add" || op == "adc" || op == "sub" || op == "sbb" || op == "cmp" ||
             op == "and" || op == "or" || op == "xor" || op == "test") {
    const auto [a,b] = two();
    const auto w = widthOf(a,b);
    const auto lhs = a.read(w), rhs = b.read(w), bits = std::to_string(w);
    std::string value;
    if (op == "add" || op == "adc" || op == "sub" || op == "sbb" || op == "cmp")
      value = (op == "add" || op == "adc" ? "add(&f," : "sub(&f,") + lhs + ',' + rhs + ',' + bits + ',' +
              (op == "adc" || op == "sbb" ? "f.c)" : "0)");
    else value = "logic(&f," + lhs + (op == "or" ? '|' : op == "xor" ? '^' : '&') + rhs + ',' + bits + ')';
    if (op == "cmp" || op == "test") out << value << ";\n";
    else a.write(out, w, value);
  } else if (op == "inc" || op == "dec" || op == "neg" || op == "not") {
    const auto a = one();
    if (!a.Width) throw std::runtime_error("expected an explicit operand size");
    const auto value = a.read(a.Width), bits = std::to_string(a.Width);
    if (op == "inc" || op == "dec") {
      out << "unsigned carry=f.c;\n";
      a.write(out, a.Width, (op == "inc" ? "add(&f," : "sub(&f,") + value + ",1," + bits + ",0)");
      out << "f.c=carry;\n";
    } else a.write(out, a.Width, op == "not" ? "~" + value : "sub(&f,0," + value + ',' + bits + ",0)");
  } else if (op == "shl" || op == "sal" || op == "shr" || op == "sar") {
    const auto [a,b] = two();
    if (!a.Width || (b.Register && (b.Register->Index != 1 || b.Register->Width != 8 ||
                                  b.Register->Offset != 0)) || b.Memory)
      throw std::runtime_error("shift requires a sized destination and an immediate or cl count");
    a.write(out, a.Width, "shift(&f," + a.read(a.Width) + ',' + b.read(8) + ',' +
        std::to_string(a.Width) + ',' + (op == "shr" ? "1)" : op == "sar" ? "2)" : "0)"));
  } else if (op == "cqo" || op == "cdq" || op == "cwd" || op == "cbw" || op == "cwde" || op == "cdqe") {
    count(0);
    if (op == "cqo" || op == "cdq" || op == "cwd") {
      const unsigned w = op == "cqo" ? 64 : op == "cdq" ? 32 : 16;
      Operand{Reg{2,w}, {}, w}.write(out, w, "0-(!!(r[0]&sign(" + std::to_string(w) + ")))");
    } else {
      const unsigned w = op == "cbw" ? 8 : op == "cwde" ? 16 : 32;
      const std::string bits = std::to_string(w);
      Operand{Reg{0,w*2}, {}, w*2}.write(out, w*2, "extend(get(r[0]," + bits + ",0)," + bits + ')');
    }
  } else if (op == "mul" || op == "imul" || op == "div" || op == "idiv") {
    if (args.empty() || args.size() > 3 || (op != "imul" && args.size() != 1))
      throw std::runtime_error("invalid multiply or divide operands");
    const auto a = operand(args[0]);
    if (!a.Width) throw std::runtime_error("expected an explicit operand size");
    const unsigned w = a.Width;
    const auto bits = std::to_string(w);
    const Operand low{Reg{0,w}, {}, w}, high{Reg{w == 8 ? 0u : 2u,w,w == 8 ? 8u : 0u}, {}, w};
    out << "U hi,lo;\n";
    if (op == "div" || op == "idiv") {
      out << "lo=divide(" << high.read(w) << ',' << low.read(w) << ',' << a.read(w) << ',' << bits << ','
          << (op == "idiv") << ",&hi);\n";
    } else {
      const auto b = args.size() < 2 ? low : operand(args[1]);
      const auto c = args.size() < 3 ? a : operand(args[2]);
      widthOf(a,b); widthOf(a,c);
      out << "lo=multiply(&f," << b.read(w) << ',' << c.read(w) << ',' << bits << ','
          << (op == "imul") << ",&hi);\n";
    }
    if (args.size() == 1) { low.write(out,w,"lo"); high.write(out,w,"hi"); }
    else a.write(out,w,"lo");
  } else if (op == "push" || op == "pop" || op == "leave") {
    if (op == "leave") {
      count(0);
      out << "r[4]=r[5]; r[5]=load(r[4],64); r[4]+=8;\n";
    } else {
      const auto a = one();
      const unsigned w = a.Width ? a.Width : 64;
      if (w != 16 && w != 64) throw std::runtime_error("stack operands must be 16-bit or 64-bit");
      if (op == "push") out << "U value=" << a.read(w) << "; r[4]-=" << w/8 << "; store(r[4]," << w << ",value);\n";
      else {
        out << "U value=load(r[4]," << w << "); r[4]+=" << w/8 << ";\n";
        a.write(out,w,"value");
      }
    }
  } else if (op == "call" || op == "jmp") {
    count(1);
    static const std::unordered_map<std::string, unsigned> darwinImports{
        {"_read",0},{"_write",1},{"_close",3},{"_lseek",8},{"_getpid",39},{"_exit",60}};
    const auto imported = darwinImports.find(args[0]);
    auto callee = std::string_view(args[0]);
    if (const auto begin = callee.find("__imp_"); begin != std::string_view::npos) {
      callee.remove_prefix(begin);
      callee = callee.substr(0,callee.find_first_of("] \t"));
    }
    const auto windowsImport = windows() ? winImport(callee) : std::nullopt;
    if (windowsImport && op == "call" && !label(args[0]))
      winCall(out,std::to_string(*windowsImport));
    else if (Source.OS == AssemblyOS::Darwin && op == "call" &&
        imported != darwinImports.end() && !label(args[0]))
      out << "{ U v=systemCall(" << imported->second << ",r[7],r[6],r[2]); r[0]=(I)v<0 ? (U)-1 : v; }\n";
    else jump(out,args[0],op == "call" ? pc+1 : 0);
  } else if (op == "ret") {
    if (args.size() > 1) throw std::runtime_error("ret expects at most one immediate operand");
    std::string_view amount = args.empty() ? "0" : std::string_view(args[0]);
    if (amount.starts_with("offset ")) amount.remove_prefix(7);
    const U64 adjustment = constant(amount,{Text,pc});
    if (adjustment > 65535) throw std::runtime_error("ret adjustment is out of range");
    Indirect = true;
    out << "if (r[4]==initialStack) return (int)r[0];\nnext=load(r[4],64); r[4]+=" << adjustment+8
        << "; goto dispatch;\n";
  } else if (op.starts_with('j') || op.starts_with("set") || op.starts_with("cmov")) {
    static const std::unordered_map<std::string, std::string_view> conditions{
        {"e","f.z"},{"z","f.z"},{"ne","!f.z"},{"nz","!f.z"},
        {"a","!f.c&&!f.z"},{"nbe","!f.c&&!f.z"},{"ae","!f.c"},{"nb","!f.c"},{"nc","!f.c"},
        {"b","f.c"},{"c","f.c"},{"nae","f.c"},{"be","f.c||f.z"},{"na","f.c||f.z"},
        {"g","!f.z&&f.s==f.o"},{"nle","!f.z&&f.s==f.o"},{"ge","f.s==f.o"},{"nl","f.s==f.o"},
        {"l","f.s!=f.o"},{"nge","f.s!=f.o"},{"le","f.z||f.s!=f.o"},{"ng","f.z||f.s!=f.o"},
        {"o","f.o"},{"no","!f.o"},{"s","f.s"},{"ns","!f.s"},
        {"p","f.p"},{"pe","f.p"},{"np","!f.p"},{"po","!f.p"},
        {"rcxz","!r[1]"},{"ecxz","!(unsigned)r[1]"},{"cxz","!(unsigned short)r[1]"}};
    const bool branch = op.starts_with('j'), set = op.starts_with("set");
    const auto condition = conditions.find(op.substr(branch ? 1 : set ? 3 : 4));
    if (condition == conditions.end()) throw std::runtime_error("unsupported condition in '" + op + "'");
    const std::string test = '(' + std::string(condition->second) + ')';
    if (branch) {
      count(1);
      if (const auto found = label(args[0]); !found || found->Part != Text)
        throw std::runtime_error("conditional branch requires a code label");
      out << "if " << test << " {\n";
      jump(out,args[0]);
      out << "}\n";
    } else if (set) {
      const auto a = one();
      if (a.Width && a.Width != 8) throw std::runtime_error("setcc requires a byte destination");
      a.write(out,8,test);
    } else {
      const auto [a,b] = two();
      const auto w = widthOf(a,b);
      if (!a.Register || w == 8) throw std::runtime_error("cmovcc requires a 16-, 32-, or 64-bit register");
      out << "U value=" << b.read(w) << ";\nif " << test << "\n";
      a.write(out,w,"value");
    }
  } else {
    throw std::runtime_error("unsupported instruction '" + op + "' in portable assembly");
  }
  out << "}\n";
}

std::string Lowering::armValue(std::string_view text) const {
  text = trim(text);
  if (text.starts_with('#') || text.starts_with('=')) text = trim(text.substr(1));
  if (const auto r = armReg(text)) return Operand{r,{},r->Width}.read(r->Width);
  const auto relocation = [&](std::string_view name, bool high) {
    return '(' + expression(trim(name),false) + (high ? "&~4095ULL)" : "&4095ULL)");
  };
  if (text.starts_with(":lo12:")) return relocation(text.substr(6),false);
  if (text.starts_with(":pg_hi21:")) return relocation(text.substr(9),true);
  if (text.ends_with("@PAGEOFF")) return relocation(text.substr(0,text.size()-8),false);
  if (text.ends_with("@PAGE")) return relocation(text.substr(0,text.size()-5),true);
  if (text.empty()) throw std::runtime_error("expected an ARM64 operand");
  return expression(text,false);
}

std::string Lowering::armModifier(std::string_view value, std::string_view opt, unsigned width) const {
  const auto space = opt.find_first_of(" \t");
  const auto kind = lowercase(opt.substr(0,space));
  const auto rest = space == std::string_view::npos ? "#0" : trim(opt.substr(space));
  const auto n = number(rest.starts_with('#') ? rest.substr(1) : rest);
  if (!n || *n >= width) throw std::runtime_error("ARM64 shift amount is out of range");
  const std::string bits = std::to_string(width);
  if (kind == "lsl" || kind == "lsr" || kind == "asr" || kind == "ror")
    return "armShift(" + armValue(value) + ',' + literal(*n) + ',' + bits + ',' +
        (kind == "lsl" ? "0)" : kind == "lsr" ? "1)" : kind == "asr" ? "2)" : "3)");
  const unsigned input = kind.ends_with('b') ? 8 : kind.ends_with('h') ? 16 :
      kind.ends_with('w') ? 32 : kind.ends_with('x') ? 64 : 0;
  if (!input || (!kind.starts_with("sxt") && !kind.starts_with("uxt")) || *n > 4)
    throw std::runtime_error("unsupported ARM64 register modifier '" + std::string(kind) + "'");
  auto result = "get(" + armValue(value) + ',' + std::to_string(input) + ",0)";
  if (kind.starts_with("sxt")) result = "extend(" + result + ',' + std::to_string(input) + ')';
  return '(' + result + "<<" + literal(*n) + ')';
}

void Lowering::armMemory(std::ostream &out, const Instruction &inst) {
  const auto &op = inst.Op;
  const auto &args = inst.Args;
  const bool pair = op == "ldp" || op == "stp" || op == "ldpsw";
  const bool loading = op.starts_with("ld");
  const std::size_t baseIndex = pair ? 2 : 1;
  if (args.size() != baseIndex+1 && args.size() != baseIndex+2)
    throw std::runtime_error("invalid operands for " + op);
  const auto r = armReg(args[0]), r2 = pair ? armReg(args[1]) : std::optional<Reg>{};
  if (!r || (pair && (!r2 || r->Width != r2->Width))) throw std::runtime_error("expected ARM64 integer registers of matching size");
  unsigned width = r->Width;
  if (op.ends_with('b')) width = 8;
  else if (op.ends_with('h')) width = 16;
  else if (op.ends_with("sw")) width = 32;
  const bool signedLoad = op.ends_with("sb") || op.ends_with("sh") || op.ends_with("sw");
  auto address = std::string_view(args[baseIndex]);
  const bool post = args.size() == baseIndex+2, pre = address.ends_with('!');
  if (pre) address.remove_suffix(1);
  std::optional<Reg> base;
  std::string displacement = "0";
  if (address.starts_with('[') && address.ends_with(']')) {
    const auto fields = splitOperands(address.substr(1,address.size()-2));
    if (fields.empty() || fields.size() > 3 || (post && fields.size()!=1))
      throw std::runtime_error("invalid ARM64 memory address");
    base = armReg(fields[0]);
    if (!base || base->Width != 64 || base->Index == 32) throw std::runtime_error("expected an ARM64 address register");
    if (post) displacement = armValue(args.back());
    else if (fields.size() == 2) displacement = armValue(fields[1]);
    else if (fields.size() == 3) displacement = armModifier(fields[1],fields[2],64);
    if (loading && (pre || post) && (base->Index==r->Index || (r2 && base->Index==r2->Index)))
      throw std::runtime_error("load writeback overlaps a destination register");
    out << "U displacement=" << displacement << ", address=" << regName(base->Index)
        << (post ? "" : "+displacement") << ";\n";
  } else {
    if (pre || post || !loading || pair) throw std::runtime_error("expected a bracketed memory address");
    if (address.starts_with('=')) {
      Operand{r,{},r->Width}.write(out,r->Width,armValue(address));
      return;
    }
    out << "U address=" << armValue(address) << ";\n";
  }
  for (unsigned index=0;index<(pair?2u:1u);++index) {
    const Reg reg = index ? *r2 : *r;
    const Operand value{reg,{},reg.Width};
    const std::string location = index ? "address+" + std::to_string(width/8) : "address";
    if (loading) {
      std::string loaded = "load(" + location + ',' + std::to_string(width) + ')';
      if (signedLoad) loaded = "extend(" + loaded + ',' + std::to_string(width) + ')';
      value.write(out,reg.Width,loaded);
    } else {
      out << "store(" << location << ',' << width << ',' << value.read(reg.Width) << ");\n";
    }
  }
  if (pre || post) out << regName(base->Index) << "+=displacement;\n";
  else if (base && post==false) out << "(void)displacement;\n";
}

std::string_view armCondition(std::string_view name) {
  static const std::unordered_map<std::string_view,std::string_view> conditions{
    {"eq","f.z"},{"ne","!f.z"},{"cs","f.c"},{"hs","f.c"},{"cc","!f.c"},{"lo","!f.c"},
    {"mi","f.s"},{"pl","!f.s"},{"vs","f.o"},{"vc","!f.o"},{"hi","f.c&&!f.z"},{"ls","!f.c||f.z"},
    {"ge","f.s==f.o"},{"lt","f.s!=f.o"},{"gt","!f.z&&f.s==f.o"},{"le","f.z||f.s!=f.o"},
    {"al","1"},{"nv","1"}};
  const auto found = conditions.find(lowercase(name));
  if (found == conditions.end()) throw std::runtime_error("unknown ARM64 condition '" + std::string(name) + "'");
  return found->second;
}

void Lowering::armInstruction(std::ostream &out, const Instruction &inst, std::size_t pc) {
  const auto &op = inst.Op;
  const auto &args = inst.Args;
  const auto count = [&](std::size_t min, std::size_t max = 0) {
    if (args.size() < min || args.size() > (max ? max : min))
      throw std::runtime_error("invalid number of operands for '" + op + "'");
  };
  const auto destination = [&]() {
    const auto r = armReg(args.front());
    if (!r) throw std::runtime_error("expected an ARM64 destination register");
    return Operand{r,{},r->Width};
  };
  const auto value = [&](std::size_t i) { return armValue(args[i]); };
  const auto target = [&](std::size_t i) {
    const auto labelPosition = label(args[i]);
    if (!labelPosition || labelPosition->Part != Text)
      throw std::runtime_error("expected a code label, got '" + args[i] + "'");
    out << "goto I" << labelPosition->Offset << ";\n";
  };
  out << 'I' << pc << ": UNUSED; {\n";
  if (op == "nop" || op == "bti") count(0,op == "bti" ? 1 : 0);
  else if (op == "svc") {
    count(1);
    const auto immediate = number(std::string_view(args[0]).starts_with('#') ? std::string_view(args[0]).substr(1) : args[0]);
    if (Source.OS == AssemblyOS::Linux && immediate == 0)
      out << "r[0]=linuxArmCall(r[8],r[0],r[1],r[2]);\n";
    else if (Source.OS == AssemblyOS::Darwin && immediate == 0x80)
      out << "r[0]=darwinSystemCall(&f,r[16]|0x2000000ULL,r[0],r[1],r[2]);\n";
    else throw std::runtime_error("unsupported ARM64 supervisor call for the selected source ABI");
  } else if (op == "b" || op == "bl" || op == "br" || op == "blr" || op == "ret") {
    if (op == "ret" && args.empty()) out << "next=r[30];\n";
    else {
      count(1);
      if ((op == "b" || op == "bl") && label(args[0])) {
        if (op == "bl") out << "r[30]=" << pc+1 << ";\n";
        target(0);
        out << "}\n";
        return;
      }
      out << "next=" << value(0) << ";\n";
    }
    if (op == "bl" || op == "blr") out << "r[30]=" << pc+1 << ";\n";
    if (windows() && op != "ret") {
      out << "if (next>=" << literal(WinImportBase) << " && next<" << literal(WinImportBase+WinImports.size()) << ") {\n";
      out << "unsigned api=(unsigned)(next-" << literal(WinImportBase) << ");\n";
      winCall(out,"api");
      if (op == "bl" || op == "blr") out << "goto I" << pc+1 << ";\n";
      else out << "next=r[30];\n";
      out << "}\n";
    }
    out << "if (!next) return (int)r[0];\ngoto dispatch;\n";
    Indirect = true;
  } else if (op.starts_with("b.") || op == "cbz" || op == "cbnz" || op == "tbz" || op == "tbnz") {
    const bool bits = op == "tbz" || op == "tbnz";
    const bool flags = op.starts_with("b.");
    const unsigned index = flags ? 0 : bits ? 2 : 1;
    count(index+1);
    out << "if (";
    if (flags) out << armCondition(std::string_view(op).substr(2));
    else if (bits) out << "(get(" << value(0) << ",1,(unsigned)(" << value(1) << "&63)) "
                       << (op == "tbz" ? "==" : "!=") << " 0)";
    else out << value(0) << (op == "cbz" ? "==" : "!=") << '0';
    out << ") {\n";
    target(index);
    out << "}\n";
  } else if (op.starts_with("ldr") || op.starts_with("ldur") || op.starts_with("str") ||
             op.starts_with("stur") || op == "ldp" || op == "ldpsw" || op == "stp") {
    constexpr std::array supported{"ldr","ldrb","ldrh","ldrsb","ldrsh","ldrsw","ldur","ldurb","ldurh",
        "ldursb","ldursh","ldursw","str","strb","strh","stur","sturb","sturh","ldp","ldpsw","stp"};
    if (std::ranges::find(supported,op)==supported.end())
      throw std::runtime_error("unsupported ARM64 memory instruction '" + op + "'");
    armMemory(out,inst);
  } else if (op == "adr" || op == "adrp" || op == "mov" || op == "movz" || op == "movn" || op == "movk" || op == "mvn") {
    const bool wide = op == "movz" || op == "movn" || op == "movk";
    count(2,wide || op == "mvn" ? 3 : 2);
    const auto dst = destination();
    std::string result = value(1);
    if (wide) {
      unsigned lane = 0;
      if (args.size()==3) {
        if (!lowercase(args[2]).starts_with("lsl #")) throw std::runtime_error("expected an lsl immediate");
        const auto shift = number(std::string_view(args[2]).substr(5));
        if (!shift || *shift >= dst.Width || *shift % 16) throw std::runtime_error("invalid ARM64 halfword shift");
        lane = static_cast<unsigned>(*shift);
      }
      const auto shift = std::to_string(lane);
      result = "((" + result + "&65535ULL)<<" + shift + ')';
      if (op=="movn") result = '~' + result;
      if (op=="movk") result = "((" + dst.read(dst.Width) + "&~(65535ULL<<" + shift + "))|" + result + ')';
    } else if (op == "adrp") result = '(' + result + "&~4095ULL)";
    else if (op == "mvn") result = '~' + (args.size()==3 ? armModifier(args[1],args[2],dst.Width) : result);
    dst.write(out,dst.Width,result);
  } else if (op == "add" || op == "adds" || op == "adc" || op == "adcs" || op == "sub" || op == "subs" ||
             op == "sbc" || op == "sbcs" || op == "cmp" || op == "cmn" || op == "neg" || op == "negs" ||
             op == "and" || op == "ands" || op == "tst" || op == "bic" || op == "bics" || op == "orr" ||
             op == "orn" || op == "eor" || op == "eon") {
    const bool compare = op == "cmp" || op == "cmn" || op == "tst";
    const bool negate = op == "neg" || op == "negs";
    const unsigned source = compare ? 0 : 1, right = source + !negate;
    count(right+1,right+2);
    const auto dst = destination();
    const auto width = dst.Width;
    const auto bits = std::to_string(width);
    const std::string lhs = negate ? "0ULL" : value(source);
    std::string rhs = args.size()==right+2 ? armModifier(args[right],args[right+1],width) : value(right);
    const bool addOp = op.starts_with("ad") || op=="cmn";
    const bool subOp = op.starts_with("su") || op.starts_with("sb") || op=="cmp" || negate;
    const bool setFlags = compare || op.ends_with('s');
    std::string result;
    if (addOp || subOp) {
      const std::string carry = op.starts_with("adc") ? "f.c" : op.starts_with("sbc") ? "!f.c" : "0";
      if (setFlags) result = std::string(addOp ? "add" : "armSub") + "(&f," + lhs + ',' + rhs + ',' + bits + ',' + carry + ')';
      else result = '(' + lhs + (addOp ? '+' : '-') + rhs + (addOp ? '+' : '-') + carry + ')';
    } else {
      if (op.starts_with("bic") || op=="orn" || op=="eon") rhs = '~' + rhs;
      const char sign = op.starts_with("or") ? '|' : op.starts_with("eo") ? '^' : '&';
      result = '(' + lhs + sign + rhs + ')';
      if (setFlags) result = "logic(&f," + result + ',' + bits + ')';
    }
    if (compare) out << result << ";\n";
    else dst.write(out,width,result);
  } else if (op == "lsl" || op == "lsr" || op == "asr" || op == "ror" || op == "lslv" ||
             op == "lsrv" || op == "asrv" || op == "rorv" || op == "sdiv" || op == "udiv" ||
             op == "mul" || op == "madd" || op == "msub" || op == "mneg" ||
             op == "smull" || op == "umull" || op == "smulh" || op == "umulh") {
    count(op == "madd" || op == "msub" ? 4 : 3);
    const auto dst = destination();
    const auto bits = std::to_string(dst.Width);
    std::string result;
    if (op == "sdiv" || op == "udiv") result = "armDiv(" + value(1) + ',' + value(2) + ',' + bits + ',' + (op=="sdiv" ? "1)" : "0)");
    else if (op == "smull") result = "(extend(" + value(1) + ",32)*extend(" + value(2) + ",32))";
    else if (op == "smulh" || op == "umulh") {
      out << "Flags unusedFlags={0}; U hi; multiply(&unusedFlags," << value(1) << ',' << value(2)
          << ",64," << (op=="smulh") << ",&hi);\n";
      result = "hi";
    } else if (op.starts_with('m') || op == "umull") {
      result = '(' + value(1) + '*' + value(2) + ')';
      if (op == "madd" || op == "msub") result = '(' + value(3) + (op=="madd" ? '+' : '-') + result + ')';
      else if (op == "mneg") result = "(0ULL-" + result + ')';
    } else {
      const char kind = op.starts_with("lsl") ? '0' : op.starts_with("lsr") ? '1' : op.starts_with("asr") ? '2' : '3';
      result = "armShift(" + value(1) + ',' + value(2) + ',' + bits + ',' + kind + ')';
    }
    dst.write(out,dst.Width,result);
  } else if (op == "csel" || op == "csinc" || op == "csinv" || op == "csneg" || op == "cset" || op == "csetm") {
    const bool set = op == "cset" || op == "csetm";
    count(set ? 2 : 4);
    const auto dst = destination();
    const std::string condition(armCondition(args.back()));
    std::string yes = set ? (op=="cset" ? "1ULL" : "~0ULL") : value(1);
    std::string no = set ? "0ULL" : value(2);
    if (op == "csinc") no = '(' + no + "+1ULL)";
    if (op == "csinv") no = '~' + no;
    if (op == "csneg") no = "(0ULL-" + no + ')';
    dst.write(out,dst.Width,"(("+condition+")?"+yes+':'+no+')');
  } else if (op == "sxtb" || op == "sxth" || op == "sxtw" || op == "uxtb" || op == "uxth" ||
             op == "uxtw" || op == "clz" || op == "cls") {
    count(2);
    const auto dst = destination();
    const unsigned width = op.ends_with('b') ? 8 : op.ends_with('h') ? 16 : 32;
    std::string result;
    if (op == "clz" || op == "cls")
      result = "armCount(" + value(1) + ',' + std::to_string(dst.Width) + (op=="cls" ? ",1)" : ",0)");
    else {
      result = "get(" + value(1) + ',' + std::to_string(width) + ",0)";
      if (op.starts_with('s')) result = "extend(" + result + ',' + std::to_string(width) + ')';
    }
    dst.write(out,dst.Width,result);
  } else throw std::runtime_error("unsupported ARM64 portable instruction '" + op + "'");
  out << "}\n";
}

std::string Lowering::compile(std::istream &input) {
  if (Source.Syntax == AssemblySyntax::Intel || Source.Syntax == AssemblySyntax::MASM) IntelSyntax = true;
  else if (Source.Syntax == AssemblySyntax::ATT) IntelSyntax = false;
  for (const auto define : Source.Defines) {
    const auto equal = define.find('=');
    const auto name = trim(define.substr(0,equal));
    const auto value = equal == std::string_view::npos ? std::optional<U64>{} : number(define.substr(equal+1));
    if (!symbol(name) || !value || !Constants.emplace(std::string(name),*value).second)
      throw std::runtime_error("expected a unique --define NAME=INTEGER");
  }
  std::string line;
  while (std::getline(input,line)) { ++Line; parseLine(line); }
  if (input.bad()) throw std::runtime_error("could not read the assembly input");
  if (Code.empty()) throw std::runtime_error("no assembly instructions");
  std::size_t entry = 1;
  std::string_view entryName = Source.Entry.empty() ? std::string_view(EntryHint) : Source.Entry;
  if (entryName.empty() && ArmAsmEntry) {
    entry = *ArmAsmEntry;
    if (entry > Code.size()) throw std::runtime_error("ENTRY must precede an instruction");
  } else if (entryName.empty()) {
    for (const char *candidate : {"_start", "_main", "main", "mainCRTStartup", "start"})
      if (const auto found = label(candidate); found && found->Part == Text) { entryName=candidate; break; }
  }
  if (!entryName.empty()) {
    const auto found = label(entryName);
    if (!found || found->Part != Text) throw std::runtime_error("unknown source entry label '" + std::string(entryName) + "'");
    entry = found->Offset;
  }
  const bool hosted = entryName == "main" || entryName == "_main";
  const unsigned stackIndex = arm() ? 31 : 4;
  const bool needsStack = hosted || std::ranges::any_of(Code, [&](const Instruction &inst) {
    if (!arm() && (inst.Op == "push" || inst.Op == "pop" || inst.Op == "call" ||
        inst.Op == "ret" || inst.Op == "leave")) return true;
    return std::ranges::any_of(inst.Args, [&](std::string_view operand) {
      constexpr std::string_view separators = " []+-*,!\t";
      for (std::size_t start = operand.find_first_not_of(separators); start != std::string_view::npos;) {
        const auto end = operand.find_first_of(separators,start);
        const auto r = sourceReg(operand.substr(start,end-start));
        if (r && r->Index == stackIndex) return true;
        start = operand.find_first_not_of(separators,end);
      }
      return false;
    });
  });
  for (const auto &value : DataValues) {
    Line = value.Line;
    U64 bits = constant(value.Expr, value.At);
    for (unsigned byte = 0; byte < value.Width; ++byte) {
      Bytes[value.At.Part][value.At.Offset+byte] = static_cast<unsigned char>(bits);
      bits >>= 8;
    }
  }
  std::ostringstream out;
  out << Runtime;
  if (windows()) {
    out << "static UNUSED const unsigned char winIat[]={\n";
    for (std::size_t i=0; i<WinImports.size(); ++i) {
      for (unsigned byte=0; byte<8; ++byte) out << (((WinImportBase+i)>>(8*byte))&255) << ',';
      out << '\n';
    }
    out << "};\n";
  }
  for (const auto part : {Data, ReadOnly, Bss}) {
    const U64 size = part == Bss ? BssSize : Bytes[part].size();
    out << "static UNUSED __attribute__((aligned(16))) " << (part == ReadOnly ? "const " : "")
        << "unsigned char section" << part << '[' << std::max<U64>(1,size) << ']';
    if (!Bytes[part].empty()) {
      out << "={\n";
      for (std::size_t index = 0; index < Bytes[part].size(); ++index) {
        out << unsigned(Bytes[part][index]) << ',';
        if (index % 24 == 23) out << '\n';
      }
      out << '}';
    }
    out << ";\n";
  }
  if (needsStack)
    out << "static __attribute__((aligned(16))) unsigned char stack[1048576];\n"
           "int main(int argc, char **argv) {\n";
  else out << "int main(void) {\n";
  out << "  UNUSED U r[" << (arm() ? 32 : 16) << "]={0}, next=0;\n";
  if (windows()) out << "  UNUSED unsigned lastError=0;\n";
  out << R"C(
  UNUSED Flags f={0};
#if defined(_WIN32)
  for (int fd=0; fd<3; ++fd) _setmode(fd,0x8000);
#endif
)C";
  if (needsStack) {
    out << R"C(
#if defined(_WIN32)
  const char *environment=GetEnvironmentStringsA();
#else
  char **envp=environ;
#endif
  U count=0;
#if defined(_WIN32)
  if (environment) for (const char *item=environment; *item; ++count) {
    while (*item) ++item;
    ++item;
  }
#else
  if (envp) while (envp[count]) ++count;
#endif
  U words=1+(unsigned)argc+1+count+1+2;
  if (words > (sizeof(stack)-64)/8) __builtin_trap();
  const U argumentStack=((U)(P)(stack+sizeof(stack))-words*8)&~(U)15;
  store(argumentStack,64,(unsigned)argc);
  for (int i=0; i<argc; ++i) store(argumentStack+8*(1+(U)i),64,(P)argv[i]);
#if defined(_WIN32)
  const char *item=environment;
  for (U i=0; i<count; ++i) {
    store(argumentStack+8*(2+(unsigned)argc+i),64,(P)item);
    while (*item) ++item;
    ++item;
  }
#else
  for (U i=0; i<count; ++i) store(argumentStack+8*(2+(unsigned)argc+i),64,(P)envp[i]);
#endif
)C";
    const unsigned frame = arm() ? 0 : windows() ? 40 : hosted ? 8 : 0;
    out << "const UNUSED U initialStack=argumentStack-" << frame << "; " << regName(stackIndex) << "=initialStack;\n";
    if (hosted) {
      const unsigned arg0 = arm() ? 0 : windows() ? 1 : 7;
      const unsigned arg1 = arm() ? 1 : windows() ? 2 : 6;
      const unsigned arg2 = arm() ? 2 : windows() ? 8 : 2;
      out << regName(arg0) << "=(unsigned)argc; " << regName(arg1) << "=argumentStack+8; "
          << regName(arg2) << "=argumentStack+8*(2+(unsigned)argc);\n";
    }
  }
  if (entry != 1) out << "goto I" << entry << ";\n";
  std::string debugFilename;
  if (Source.DebugLines) {
    for (unsigned char ch : Filename) {
      if (ch == '\\' || ch == '"') debugFilename += '\\';
      if (ch < 32 || ch == 127) {
        debugFilename += '\\';
        for (const int shift : {6,3,0}) debugFilename += static_cast<char>('0'+((ch>>shift)&7));
      } else debugFilename += static_cast<char>(ch);
    }
  }
  for (std::size_t index = 0; index < Code.size(); ++index) {
    Line = Code[index].Line;
    if (Source.DebugLines) out << "#line " << Line << " \"" << debugFilename << "\"\n";
    if (arm()) armInstruction(out,Code[index],index+1);
    else instruction(out,Code[index],index+1);
  }
  out << 'I' << Code.size()+1 << ": UNUSED; return (int)r[0];\n";
  if (Indirect) {
    out << "dispatch: switch(next) {\n";
    for (std::size_t pc = 1; pc <= Code.size()+1; ++pc)
      out << "case " << pc << ": goto I" << pc << ";\n";
    out << "default: __builtin_trap(); }\n";
  }
  out << "}\n";
  return std::move(out).str();
}

} // namespace

bool lowerPortableAssembly(std::istream &input, std::string_view filename,
                           const AssemblySource &configuration, std::string &source,
                           std::ostream &diagnostics) {
  Lowering lowering(configuration,filename);
  try {
    source = lowering.compile(input);
    return true;
  } catch (const std::exception &error) {
    diagnostics << filename << ':' << lowering.Line << ":1: error: " << error.what() << '\n';
    return false;
  }
}
