#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include "Common/Math.hpp"

namespace Luma::Engine::UE3 {

// Row vectors. Keep the translated camera math in double precision, even on a float32 renderer.
using Matrix = std::array<std::array<double, 4>, 4>;
using ShaderMatrix = std::array<Math::float4, 4>;

inline constexpr Matrix IDENTITY = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}}};
inline constexpr ShaderMatrix SHADER_IDENTITY = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}}};

struct View
{
   Matrix translated_view_projection;
   std::array<double, 3> pre_view_translation;
};

inline Matrix Multiply(const Matrix& lhs, const Matrix& rhs)
{
   Matrix result = {};
   for (std::size_t row = 0; row < 4; ++row)
      for (std::size_t column = 0; column < 4; ++column)
         for (std::size_t inner = 0; inner < 4; ++inner)
            result[row][column] += lhs[row][inner] * rhs[inner][column];
   return result;
}

inline bool Invert(Matrix matrix, Matrix& inverse)
{
   inverse = IDENTITY;
   for (std::size_t column = 0; column < 4; ++column)
   {
      std::size_t pivot = column;
      for (std::size_t row = column + 1; row < 4; ++row)
         if (std::abs(matrix[row][column]) > std::abs(matrix[pivot][column]))
            pivot = row;
      const double divisor = matrix[pivot][column];
      if (!std::isfinite(divisor) || std::abs(divisor) < 1e-12)
         return false;
      matrix[column].swap(matrix[pivot]);
      inverse[column].swap(inverse[pivot]);
      for (std::size_t entry = 0; entry < 4; ++entry)
      {
         matrix[column][entry] /= divisor;
         inverse[column][entry] /= divisor;
      }
      for (std::size_t row = 0; row < 4; ++row)
      {
         if (row == column)
            continue;
         const double factor = matrix[row][column];
         for (std::size_t entry = 0; entry < 4; ++entry)
         {
            matrix[row][entry] -= factor * matrix[column][entry];
            inverse[row][entry] -= factor * inverse[column][entry];
         }
      }
   }
   return true;
}

struct ViewHistory
{
   View previous = {};
   uint64_t frame = 0;
   bool valid = false;

   bool Advance(const View& current, uint64_t next_frame, bool cut, ShaderMatrix& reprojection)
   {
      Matrix inverse;
      const bool usable = Invert(current.translated_view_projection, inverse);
      const bool has_history = usable && valid && frame + 1 == next_frame && !cut;
      reprojection = SHADER_IDENTITY;
      if (has_history)
      {
         Matrix translation = IDENTITY;
         for (std::size_t axis = 0; axis < 3; ++axis)
            translation[3][axis] = previous.pre_view_translation[axis] - current.pre_view_translation[axis];
         const Matrix matrix = Multiply(Multiply(inverse, translation), previous.translated_view_projection);
         for (std::size_t row = 0; row < 4; ++row)
            reprojection[row] = {float(matrix[row][0]), float(matrix[row][1]), float(matrix[row][2]), float(matrix[row][3])};
      }
      previous = current;
      frame = next_frame;
      valid = usable;
      return has_history;
   }
};
} // namespace Luma::Engine::UE3
