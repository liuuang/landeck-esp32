#include "oled_rule.h"

#include <string.h>

namespace OledRules {
namespace {

constexpr size_t MaxSource = 768;
constexpr uint8_t MaxDepth = 16;
constexpr int CellRadius = 8;
constexpr int CellDiameter = 2 * CellRadius + 1;

enum class Token : uint8_t {
  End, Invalid, Number, Name, Open, Close, Comma, Question, Colon,
  Plus, Minus, Star, Slash, Percent, Not, Equal, NotEqual,
  Less, LessEqual, Greater, GreaterEqual, And, Or
};

bool isDigit(char ch) {
  return ch >= '0' && ch <= '9';
}

bool isNameStart(char ch) {
  return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '_';
}

uint8_t precedence(Token token) {
  switch (token) {
    case Token::Or: return 2;
    case Token::And: return 3;
    case Token::Equal:
    case Token::NotEqual: return 4;
    case Token::Less:
    case Token::LessEqual:
    case Token::Greater:
    case Token::GreaterEqual: return 5;
    case Token::Plus:
    case Token::Minus: return 6;
    case Token::Star:
    case Token::Slash:
    case Token::Percent: return 7;
    default: return 0;
  }
}

int16_t saturate(int32_t value) {
  if (value > INT16_MAX) return INT16_MAX;
  if (value < INT16_MIN) return INT16_MIN;
  return static_cast<int16_t>(value);
}

uint8_t readCell(const Grid& grid, int x, int y) {
  if (!grid.cells) return 0;
  if (x < 0 || x >= grid.width || y < 0 || y >= grid.height) {
    if (!grid.wrap) return 0;
    x %= grid.width;
    y %= grid.height;
    if (x < 0) x += grid.width;
    if (y < 0) y += grid.height;
  }
  return grid.cells[y * grid.width + x];
}

uint8_t countNeighbors(const Context& ctx, uint8_t state) {
  uint8_t count = 0;
  for (int dy = -1; dy <= 1; ++dy) {
    for (int dx = -1; dx <= 1; ++dx) {
      if (dx || dy) count += readCell(*ctx.grid, ctx.x + dx, ctx.y + dy) == state;
    }
  }
  return count;
}

uint8_t randomByte(const Context& ctx, int16_t salt) {
  uint32_t value = ctx.seed;
  value ^= uint32_t(ctx.x) * 0x9e3779b9u;
  value ^= uint32_t(ctx.y) * 0x85ebca6bu;
  value ^= uint32_t(ctx.frame & 0x7fffu) * 0xc2b2ae35u;
  value ^= uint32_t(uint16_t(salt)) * 0x27d4eb2du;
  value = (value ^ (value >> 16)) * 0x7feb352du;
  value = (value ^ (value >> 15)) * 0x846ca68bu;
  return static_cast<uint8_t>(value ^ (value >> 16));
}

}  // namespace

class Compiler {
public:
  Compiler(Text text, Expression& program) : m_text(text), m_program(program) {}

  bool compile(size_t& errorOffset) {
    advance();
    if (!expression(1, 0) || !expect(Token::End) || m_stackDepth != 1) {
      errorOffset = m_tokenStart;
      return false;
    }
    m_program.m_cost = worstCaseCost();
    return true;
  }

private:
  using Op = Expression::Op;
  using Instruction = Expression::Instruction;

  Text m_text;
  Expression& m_program;
  size_t m_cursor = 0;
  size_t m_tokenStart = 0;
  Token m_token = Token::End;
  int32_t m_number = 0;
  int m_stackDepth = 0;

  bool readIf(char ch) {
    if (m_cursor == m_text.size || m_text.data[m_cursor] != ch) return false;
    ++m_cursor;
    return true;
  }

  void advance() {
    while (m_cursor < m_text.size &&
           (m_text.data[m_cursor] == ' ' || m_text.data[m_cursor] == '\t')) ++m_cursor;
    m_tokenStart = m_cursor;
    if (m_cursor == m_text.size) {
      m_token = Token::End;
      return;
    }

    const char ch = m_text.data[m_cursor++];
    switch (ch) {
      case '(': m_token = Token::Open; return;
      case ')': m_token = Token::Close; return;
      case ',': m_token = Token::Comma; return;
      case '?': m_token = Token::Question; return;
      case ':': m_token = Token::Colon; return;
      case '+': m_token = Token::Plus; return;
      case '-': m_token = Token::Minus; return;
      case '*': m_token = Token::Star; return;
      case '/': m_token = Token::Slash; return;
      case '%': m_token = Token::Percent; return;
      case '!': m_token = readIf('=') ? Token::NotEqual : Token::Not; return;
      case '=': m_token = readIf('=') ? Token::Equal : Token::Invalid; return;
      case '<': m_token = readIf('=') ? Token::LessEqual : Token::Less; return;
      case '>': m_token = readIf('=') ? Token::GreaterEqual : Token::Greater; return;
      case '&': m_token = readIf('&') ? Token::And : Token::Invalid; return;
      case '|': m_token = readIf('|') ? Token::Or : Token::Invalid; return;
      default: break;
    }
    if (isDigit(ch)) {
      m_number = ch - '0';
      while (m_cursor < m_text.size && isDigit(m_text.data[m_cursor])) {
        if (m_number <= 32768) m_number = m_number * 10 + m_text.data[m_cursor] - '0';
        ++m_cursor;
      }
      m_token = Token::Number;
    } else if (isNameStart(ch)) {
      while (m_cursor < m_text.size &&
             (isNameStart(m_text.data[m_cursor]) || isDigit(m_text.data[m_cursor]))) ++m_cursor;
      m_token = Token::Name;
    } else {
      m_token = Token::Invalid;
    }
  }

  bool expect(Token token) {
    if (m_token != token) return false;
    advance();
    return true;
  }

  bool named(const char* name) const {
    const size_t size = m_cursor - m_tokenStart;
    return size == strlen(name) && memcmp(m_text.data + m_tokenStart, name, size) == 0;
  }

  bool emit(Op op, int stackChange, int16_t operand = 0) {
    const int depth = m_stackDepth + stackChange;
    if (m_program.m_size == Expression::MaxInstructions || depth < 0 ||
        depth > Expression::MaxStack) return false;
    m_stackDepth = depth;
    m_program.m_code[m_program.m_size++] = {op, operand};
    return true;
  }

  void finishJump(uint8_t index) {
    m_program.m_code[index].operand = m_program.m_size;
  }

  uint16_t worstCaseCost() const {
    uint16_t remaining[Expression::MaxInstructions + 1]{};
    for (int i = m_program.m_size - 1; i >= 0; --i) {
      const Instruction& instruction = m_program.m_code[i];
      uint16_t tail = remaining[i + 1];
      if (instruction.op == Op::Jump) {
        tail = remaining[instruction.operand];
      } else if (instruction.op == Op::JumpIfFalse || instruction.op == Op::JumpIfTrue) {
        const uint16_t target = remaining[instruction.operand];
        if (target > tail) tail = target;
      }
      uint8_t weight = 1;
      if (instruction.op == Op::Cell) weight = 2;
      if (instruction.op == Op::CountNeighbors) weight = 8;
      remaining[i] = weight + tail;
    }
    return remaining[0];
  }

  static Op binaryOperator(Token token) {
    switch (token) {
      case Token::Plus: return Op::Add;
      case Token::Minus: return Op::Subtract;
      case Token::Star: return Op::Multiply;
      case Token::Slash: return Op::Divide;
      case Token::Percent: return Op::Remainder;
      case Token::Equal: return Op::Equal;
      case Token::NotEqual: return Op::NotEqual;
      case Token::Less: return Op::Less;
      case Token::LessEqual: return Op::LessEqual;
      case Token::Greater: return Op::Greater;
      default: return Op::GreaterEqual;
    }
  }

  bool expression(uint8_t minimum, uint8_t depth) {
    if (depth > MaxDepth || !unary(depth)) return false;
    while (true) {
      const Token token = m_token;
      if (token == Token::Question && minimum == 1) {
        advance();
        if (!conditional(depth + 1)) return false;
        continue;
      }
      const uint8_t binding = precedence(token);
      if (binding < minimum) return true;
      advance();
      if (token == Token::And || token == Token::Or) {
        if (!logical(token, binding + 1, depth + 1)) return false;
      } else if (!expression(binding + 1, depth + 1) || !emit(binaryOperator(token), -1)) {
        return false;
      }
    }
  }

  bool conditional(uint8_t depth) {
    const uint8_t elseJump = m_program.m_size;
    if (!emit(Op::JumpIfFalse, -1)) return false;
    const int base = m_stackDepth;
    if (!expression(1, depth) || !expect(Token::Colon)) return false;
    const uint8_t endJump = m_program.m_size;
    if (!emit(Op::Jump, 0)) return false;
    finishJump(elseJump);
    m_stackDepth = base;
    if (!expression(1, depth)) return false;
    finishJump(endJump);
    return true;
  }

  bool logical(Token token, uint8_t binding, uint8_t depth) {
    const bool whenTrue = token == Token::Or;
    const uint8_t shortJump = m_program.m_size;
    if (!emit(whenTrue ? Op::JumpIfTrue : Op::JumpIfFalse, -1)) return false;
    const int base = m_stackDepth;
    if (!expression(binding, depth) || !emit(Op::Boolean, 0)) return false;
    const uint8_t endJump = m_program.m_size;
    if (!emit(Op::Jump, 0)) return false;
    finishJump(shortJump);
    m_stackDepth = base;
    if (!emit(Op::Value, 1, whenTrue)) return false;
    finishJump(endJump);
    return true;
  }

  bool unary(uint8_t depth) {
    const Token token = m_token;
    if (token == Token::Plus || token == Token::Minus || token == Token::Not) {
      advance();
      if (token == Token::Minus && m_token == Token::Number && m_number == 32768) {
        advance();
        return emit(Op::Value, 1, INT16_MIN);
      }
      if (!expression(8, depth + 1)) return false;
      if (token == Token::Plus) return true;
      return emit(token == Token::Minus ? Op::Negate : Op::Not, 0);
    }
    if (expect(Token::Open)) return expression(1, depth + 1) && expect(Token::Close);
    if (token == Token::Number && m_number <= INT16_MAX) {
      const int16_t number = static_cast<int16_t>(m_number);
      advance();
      return emit(Op::Value, 1, number);
    }
    return token == Token::Name && name(depth);
  }

  bool signedLiteral(int limit, int& value) {
    const bool negative = expect(Token::Minus);
    if (!negative) expect(Token::Plus);
    if (m_token != Token::Number || m_number > limit) return false;
    value = negative ? -m_number : m_number;
    advance();
    return true;
  }

  bool name(uint8_t depth) {
    struct Symbol { const char* name; Op op; };
    static constexpr Symbol variables[] = {
      {"x", Op::X}, {"y", Op::Y}, {"width", Op::Width}, {"height", Op::Height},
      {"frame", Op::Frame}, {"state", Op::State}, {"level", Op::Level}
    };
    for (const Symbol& symbol : variables) {
      if (!named(symbol.name)) continue;
      advance();
      return emit(symbol.op, 1);
    }
    if (named("cell")) {
      int dx, dy;
      advance();
      if (!expect(Token::Open) || !signedLiteral(CellRadius, dx) || !expect(Token::Comma) ||
          !signedLiteral(CellRadius, dy) || !expect(Token::Close)) return false;
      const int16_t offset = static_cast<int16_t>((dy + CellRadius) * CellDiameter + dx + CellRadius);
      return emit(Op::Cell, 1, offset);
    }
    if (named("countNeighbors")) {
      advance();
      if (!expect(Token::Open) || m_token != Token::Number || m_number > 3) return false;
      const int16_t state = static_cast<int16_t>(m_number);
      advance();
      return expect(Token::Close) && emit(Op::CountNeighbors, 1, state);
    }
    if (named("random")) {
      advance();
      return expect(Token::Open) && expression(1, depth + 1) && expect(Token::Close) &&
             emit(Op::Random, 0);
    }
    return false;
  }
};

bool Expression::compile(Text text, size_t& errorOffset) {
  m_size = 0;
  m_cost = 0;
  errorOffset = 0;
  if (!text.data || text.size > MaxSource) return false;
  Compiler compiler(text, *this);
  if (compiler.compile(errorOffset)) return true;
  m_size = 0;
  return false;
}

bool Expression::evaluate(const Context& ctx, int16_t& result) const {
  if (!m_size || !ctx.grid || ctx.x >= ctx.grid->width || ctx.y >= ctx.grid->height) return false;
  int16_t stack[MaxStack];
  uint8_t size = 0;
  uint8_t pc = 0;
  while (pc < m_size) {
    const Instruction& instruction = m_code[pc++];
    const int16_t arg = instruction.operand;
    switch (instruction.op) {
      case Op::Value: stack[size++] = arg; break;
      case Op::X: stack[size++] = ctx.x; break;
      case Op::Y: stack[size++] = ctx.y; break;
      case Op::Width: stack[size++] = ctx.grid->width; break;
      case Op::Height: stack[size++] = ctx.grid->height; break;
      case Op::Frame: stack[size++] = ctx.frame & 0x7fffu; break;
      case Op::State: stack[size++] = readCell(*ctx.grid, ctx.x, ctx.y); break;
      case Op::Level: stack[size++] = ctx.level; break;
      case Op::Cell:
        stack[size++] = readCell(*ctx.grid, ctx.x + (arg % CellDiameter) - CellRadius,
                                 ctx.y + (arg / CellDiameter) - CellRadius);
        break;
      case Op::CountNeighbors: stack[size++] = countNeighbors(ctx, static_cast<uint8_t>(arg)); break;
      case Op::Random: stack[size - 1] = randomByte(ctx, stack[size - 1]); break;
      case Op::Negate: stack[size - 1] = saturate(-int32_t(stack[size - 1])); break;
      case Op::Not: stack[size - 1] = !stack[size - 1]; break;
      case Op::Boolean: stack[size - 1] = stack[size - 1] != 0; break;
      case Op::Jump: pc = static_cast<uint8_t>(arg); break;
      case Op::JumpIfFalse: if (!stack[--size]) pc = static_cast<uint8_t>(arg); break;
      case Op::JumpIfTrue: if (stack[--size]) pc = static_cast<uint8_t>(arg); break;
      default: {
        const int32_t rhs = stack[--size];
        const int32_t lhs = stack[size - 1];
        int32_t value = 0;
        switch (instruction.op) {
          case Op::Add: value = lhs + rhs; break;
          case Op::Subtract: value = lhs - rhs; break;
          case Op::Multiply: value = lhs * rhs; break;
          case Op::Divide: if (rhs) value = lhs / rhs; break;
          case Op::Remainder: if (rhs) value = lhs % rhs; break;
          case Op::Equal: value = lhs == rhs; break;
          case Op::NotEqual: value = lhs != rhs; break;
          case Op::Less: value = lhs < rhs; break;
          case Op::LessEqual: value = lhs <= rhs; break;
          case Op::Greater: value = lhs > rhs; break;
          case Op::GreaterEqual: value = lhs >= rhs; break;
          default: return false;
        }
        stack[size - 1] = saturate(value);
        break;
      }
    }
  }
  if (size != 1) return false;
  result = stack[0];
  return true;
}

}  // namespace OledRules
