#pragma once

#include "Dimension.h"
#include "Position.h"
#include "ava/debug/print_members_on.h"

namespace ava::tui::terminal {

// class Rectangle
//
// A block of terminal cells: the Position of its top-left cell and its Dimension.
// A Rectangle with zero rows or zero columns is empty and contains no cells.
//
class Rectangle
{
 private:
  Position top_left_;   // The position of the top-left cell.
  Dimension size_;      // The number of rows and columns.

 public:
  // Construct an empty Rectangle at (0, 0).
  Rectangle() : top_left_{0, 0}, size_{0, 0} { }

  // Construct a Rectangle with its top-left cell at `top_left` and `size` rows and columns.
  Rectangle(Position top_left, Dimension size) : top_left_(top_left), size_(size) { }

  // Accessors.
  Position top_left() const { return top_left_; }
  Dimension size() const { return size_; }

  // Return true iff this Rectangle contains no cells.
  bool empty() const { return size_.height() == 0 || size_.width() == 0; }

  // Return true iff `pos` is one of the cells of this Rectangle.
  bool contains(Position pos) const
  {
    // The unsigned subtraction wraps around to a large value when pos is above or left of top_left_,
    // so that each comparison checks both ends of the range.
    return pos.row() - top_left_.row() < size_.height() && pos.col() - top_left_.col() < size_.width();
  }

  // Return true iff this Rectangle and `other` have at least one cell in common.
  bool intersects(Rectangle const& other) const
  {
    if (empty() || other.empty())
      return false;
    return top_left_.row() < other.top_left_.row() + other.size_.height() && other.top_left_.row() < top_left_.row() + size_.height() &&
           top_left_.col() < other.top_left_.col() + other.size_.width() && other.top_left_.col() < top_left_.col() + size_.width();
  }

  friend bool operator==(Rectangle const& lhs, Rectangle const& rhs)
  {
    return lhs.top_left_.row() == rhs.top_left_.row() && lhs.top_left_.col() == rhs.top_left_.col() && lhs.size_.height() == rhs.size_.height() &&
           lhs.size_.width() == rhs.size_.width();
  }

  AVA_DEBUG_PRINT_MEMBERS_ON
};

} // namespace ava::tui::terminal
