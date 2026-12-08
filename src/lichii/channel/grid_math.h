// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>

// Paged tile grid of the Channel home, free of Qt so it can be unit-tested.
namespace Channel::Grid {

struct Shape {
    int columns;
    int rows;
};

// The Channel home's grid for a grid area of width x height: five by three when there is room,
// fewer when tiles would get small. Asked-for columns (1-6) and rows (1-4) are kept while tiles
// stay at least 70 x 50; 0 means fit to the window.
[[nodiscard]] constexpr Shape FitShape(double width, double height, int want_columns,
                                       int want_rows, int gap) {
    const auto fit = [gap](double space, int least) {
        return std::max(1, static_cast<int>((space + gap) / (least + gap)));
    };
    const int columns = want_columns > 0
                            ? std::min(std::clamp(want_columns, 1, 6), fit(width, 70))
                            : std::clamp(fit(width, 150), 1, 5);
    const int rows = want_rows > 0 ? std::min(std::clamp(want_rows, 1, 4), fit(height, 50))
                                   : std::clamp(fit(height, 100), 1, 3);
    return {columns, rows};
}

[[nodiscard]] constexpr int PageSize(Shape shape) {
    return shape.columns * shape.rows;
}

// There are always at least min_pages screens to scroll through; more appear as games are added.
[[nodiscard]] constexpr int PageCount(int items, Shape shape, int min_pages = 2) {
    return std::max(min_pages, (items + PageSize(shape) - 1) / PageSize(shape));
}

enum class Move { Left, Right, Up, Down };

// Where the focus goes when it leaves the tiles of the current page.
enum class Exit { None, LeftArrow, RightArrow, Top, Bar };

struct Cursor {
    int index; // Absolute tile index; unchanged when the focus leaves the grid.
    Exit exit;
};

// Moves the selection one step within its page. Off the left or right edge it reaches the page
// arrows, above the top row the header, below the bottom row (or with no tile below) the bar.
[[nodiscard]] constexpr Cursor Step(int index, int items, Shape shape, Move move) {
    if (items <= 0) {
        switch (move) {
        case Move::Left:
            return {-1, Exit::LeftArrow};
        case Move::Right:
            return {-1, Exit::RightArrow};
        case Move::Up:
            return {-1, Exit::Top};
        case Move::Down:
            return {-1, Exit::Bar};
        }
    }
    index = std::clamp(index, 0, items - 1);
    const int page_size = PageSize(shape);
    const int page = index / page_size;
    const int slot = index % page_size;
    const int col = slot % shape.columns;
    const int row = slot / shape.columns;
    switch (move) {
    case Move::Left:
        return col > 0 ? Cursor{index - 1, Exit::None} : Cursor{index, Exit::LeftArrow};
    case Move::Right:
        return col < shape.columns - 1 && index + 1 < items ? Cursor{index + 1, Exit::None}
                                                             : Cursor{index, Exit::RightArrow};
    case Move::Up:
        return row > 0 ? Cursor{index - shape.columns, Exit::None} : Cursor{index, Exit::Top};
    case Move::Down:
        if (row < shape.rows - 1 && index + shape.columns < items &&
            (index + shape.columns) / page_size == page) {
            return {index + shape.columns, Exit::None};
        }
        return {index, Exit::Bar};
    }
    return {index, Exit::None};
}

// The tile to focus when the focus comes back into a page: the same slot if the page has it,
// otherwise its last tile; -1 for an empty page.
[[nodiscard]] constexpr int EnterPage(int page, int slot, int items, Shape shape) {
    const int first = page * PageSize(shape);
    if (first >= items) {
        return -1;
    }
    return std::min(first + std::clamp(slot, 0, PageSize(shape) - 1), items - 1);
}

} // namespace Channel::Grid
