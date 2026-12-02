#pragma once

#include <stddef.h>
#include <stdint.h>

namespace OledRules {

struct Text {
  const char* data;
  size_t size;
};

struct Grid {
  const uint8_t* cells;
  uint8_t width;
  uint8_t height;
  bool wrap;
};

struct Context {
  const Grid* grid;
  uint8_t x;
  uint8_t y;
  uint8_t level;
  uint16_t frame;
  uint32_t seed;
};

class Expression {
public:
  bool compile(Text text, size_t& errorOffset);
  bool evaluate(const Context& context, int16_t& result) const;
  uint16_t cost() const { return m_cost; }

private:
  friend class Compiler;

  enum class Op : uint8_t {
    Value, X, Y, Width, Height, Frame, State, Level, Cell, CountNeighbors, Random,
    Negate, Not, Boolean,
    Add, Subtract, Multiply, Divide, Remainder,
    Equal, NotEqual, Less, LessEqual, Greater, GreaterEqual,
    Jump, JumpIfFalse, JumpIfTrue
  };

  struct Instruction {
    Op op;
    int16_t operand;
  };

  static constexpr uint8_t MaxInstructions = 96;
  static constexpr uint8_t MaxStack = 16;

  Instruction m_code[MaxInstructions]{};
  uint16_t m_cost = 0;
  uint8_t m_size = 0;
};

}  // namespace OledRules
