#include "layout.hpp"
#include "layout_table.hpp"
#include "lib/log.h"

// intrinsic sizing and used layout resolve the same edges over their own scratch grids.
static uint8_t get_border_style_priority(CssEnum style) {
    switch (style) {
        case CSS_VALUE_HIDDEN:  return 255; // Always wins
        case CSS_VALUE_NONE:    return 0;   // Always loses
        case CSS_VALUE_DOUBLE:  return 8;
        case CSS_VALUE_SOLID:   return 7;
        case CSS_VALUE_DASHED:  return 6;
        case CSS_VALUE_DOTTED:  return 5;
        case CSS_VALUE_RIDGE:   return 4;
        case CSS_VALUE_OUTSET:  return 3;
        case CSS_VALUE_GROOVE:  return 2;
        case CSS_VALUE_INSET:   return 1;
        default:                return 0;
    }
}

CollapsedBorder layout_table_collapsed_winner(const CollapsedBorder& a, const CollapsedBorder& b) {
    if (a.style == CSS_VALUE_HIDDEN) {
        CollapsedBorder result = a;
        result.width = 0;
        return result;
    }
    if (b.style == CSS_VALUE_HIDDEN) {
        CollapsedBorder result = b;
        result.width = 0;
        return result;
    }
    if (a.style == CSS_VALUE_NONE && b.style == CSS_VALUE_NONE) return a;
    if (a.style == CSS_VALUE_NONE) return b;
    if (b.style == CSS_VALUE_NONE) return a;
    if (a.width > b.width) return a;
    if (b.width > a.width) return b;
    uint8_t a_pri = get_border_style_priority(a.style);
    uint8_t b_pri = get_border_style_priority(b.style);
    if (a_pri > b_pri) return a;
    if (b_pri > a_pri) return b;
    return a;
}

static CollapsedBorder get_boundary_border(const BoundaryProp* bound, int side) {
    CollapsedBorder border;
    if (!bound || !bound->border) return border;
    const BorderProp* bp = bound->border;
    if (side < 0 || side >= 4) return border;
    float widths[4] = {bp->width.top, bp->width.right, bp->width.bottom, bp->width.left};
    CssEnum styles[4] = {bp->top_style, bp->right_style, bp->bottom_style, bp->left_style};
    Color colors[4] = {bp->top_color, bp->right_color, bp->bottom_color, bp->left_color};
    border.width = widths[side];
    border.style = styles[side];
    border.color = colors[side];
    border.priority = get_border_style_priority(border.style);
    return border;
}

DomElement* LayoutTableBorderGrid::cell(int row, int column) const {
    if (!cells || row < 0 || row >= row_count || column < 0 || column >= column_count) return nullptr;
    return cells[(size_t)row * (size_t)column_count + (size_t)column];
}

bool LayoutTableBorderGrid::edge_is_spanned(const LayoutTableAxis& axis,
                                           int row, int column) const {
    if (!axis.has_previous(row, column) || !axis.has_next(row, column)) return false;
    DomElement* current = cell(row, column);
    return current && current == cell(axis.previous_row(row, column),
        axis.previous_col(row, column));
}

LayoutTableAxis layout_table_border_axis(DomElement* table, int rows, int columns,
                                         bool row_edges) {
    LayoutLogicalSides sides = layout_element_logical_sides(table);
    return LayoutTableAxis(rows, columns, row_edges,
        row_edges ? sides.block_start : sides.inline_start,
        row_edges ? sides.block_end : sides.inline_end);
}

LayoutTableBorderGrid layout_table_border_grid_create(ScratchScope* scope,
        DomElement* table, int rows, int columns) {
    LayoutTableBorderGrid grid;
    if (!scope || !table || rows <= 0 || columns <= 0) return grid;
    grid.table = table;
    grid.row_count = rows;
    grid.column_count = columns;
    grid.rows = scope->array_zero<DomElement*>(rows);
    grid.row_groups = scope->array_zero<DomElement*>(rows);
    grid.cells = scope->array_zero<DomElement*>((size_t)rows * (size_t)columns);
    grid.columns = scope->array_zero<DomElement*>(columns);
    grid.column_groups = scope->array_zero<DomElement*>(columns);
    if (!grid.rows || !grid.row_groups || !grid.cells || !grid.columns || !grid.column_groups) {
        log_error("table_border_grid_alloc_failed: rows=%d columns=%d", rows, columns);
        return {};
    }
    layout_table_visit_source_columns(table, &grid,
        [](void* context, DomElement* source, size_t first, size_t span, bool) {
            auto* grid = static_cast<LayoutTableBorderGrid*>(context);
            bool group = layout_resolved_display(source).inner == CSS_VALUE_TABLE_COLUMN_GROUP;
            DomElement** targets = group ? grid->column_groups : grid->columns;
            for (size_t column = first; column < (size_t)grid->column_count && column - first < span; column++)
                if (!targets[column]) targets[column] = source;
        });
    return grid;
}

static LayoutTableBorderGrid table_used_border_grid_create(
        ScratchScope* scope, ViewTable* table, const TableMetadata* meta) {
    LayoutTableBorderGrid grid = layout_table_border_grid_create(
        scope, table, meta->row_count, meta->column_count);
    if (!grid.cells) return grid;
    int row_index = 0;
    for (ViewTableRow* row = table->first_row(); row && row_index < grid.row_count;
         row = table->next_row(row), row_index++) {
        grid.rows[row_index] = row;
        ViewBlock* group = row->parent_row_group();
        if (group && group->view_type == RDT_VIEW_TABLE_ROW_GROUP) grid.row_groups[row_index] = group;
        row->each_cell([&](ViewTableCell* cell) {
            if (!cell || !cell->td) return;
            int first_row = max(0, cell->td->row_index);
            int first_column = max(0, cell->td->col_index);
            int last_row = min(grid.row_count, cell->td->row_index + cell->td->row_span);
            int last_column = min(grid.column_count, cell->td->col_index + cell->td->col_span);
            for (int r = first_row; r < last_row; r++) {
                for (int c = first_column; c < last_column; c++) {
                    DomElement*& slot = grid.cells[(size_t)r * (size_t)grid.column_count + (size_t)c];
                    if (!slot) slot = cell;
                }
            }
        });
    }
    return grid;
}

static void apply_collapsed_border_to_cell(LayoutContext* lycon, ViewTableCell* cell,
                                           const CollapsedBorder& border, int side) {
    if (!cell || !cell->td) return;
    if (side < 0 || side >= 4) return;
    CollapsedBorder** targets[4] = {&cell->td->top_resolved, &cell->td->right_resolved,
                                    &cell->td->bottom_resolved, &cell->td->left_resolved};
    CollapsedBorder** target = targets[side];
    if (!*target) {
        *target = (CollapsedBorder*)alloc_prop(lycon, sizeof(CollapsedBorder));
        if (!*target) {
            log_error("Failed to allocate CollapsedBorder");
            return;
        }
    }
    (*target)->width = border.width;
    (*target)->style = border.style;
    (*target)->color = border.color;
    (*target)->priority = border.priority;
}

static void apply_collapsed_border_pair(LayoutContext* lycon, const LayoutTableBorderGrid& grid,
                                        const CollapsedBorder& winner,
                                        const LayoutTableAxis& axis, int row, int col) {
    // an internal span segment cannot overwrite the spanning cell's outer edges.
    if (grid.edge_is_spanned(axis, row, col)) return;
    if (axis.has_previous(row, col)) {
        auto* previous = static_cast<ViewTableCell*>(grid.cell(
            axis.previous_row(row, col), axis.previous_col(row, col)));
        apply_collapsed_border_to_cell(lycon, previous, winner, axis.previous_side());
    }
    if (axis.has_next(row, col)) {
        auto* next = static_cast<ViewTableCell*>(grid.cell(row, col));
        apply_collapsed_border_to_cell(lycon, next, winner, axis.next_side());
    }
}

CollapsedBorder* layout_table_cell_resolved_border(ViewTableCell* cell, int side) {
    if (!cell || !cell->td) return nullptr;
    switch (side) {
        case 0: return cell->td->top_resolved;
        case 1: return cell->td->right_resolved;
        case 2: return cell->td->bottom_resolved;
        case 3: return cell->td->left_resolved;
        default: return nullptr;
    }
}

static void table_update_collapsed_edge(ViewTable* table, TableMetadata* meta,
                                        const LayoutTableBorderGrid& grid,
                                        bool horizontal, bool start) {
    LayoutTableAxis axis = layout_table_border_axis(
        table, meta->row_count, meta->column_count, horizontal);
    int fixed = axis.fixed_index(start);
    CssBoxSide side = axis.table_side(start);
    float* max_width = axis.collapsed_edge(meta, start);
    for (int index = 0; index < axis.slot_count; index++) {
        int row = axis.row(fixed, index);
        int col = axis.col(fixed, index);
        CollapsedBorder* border = layout_table_cell_resolved_border(
            static_cast<ViewTableCell*>(grid.cell(row, col)), side);
        if (border && border->width > *max_width) *max_width = border->width;
    }
}

CollapsedBorder layout_table_collapsed_edge(const LayoutTableBorderGrid& grid,
        const LayoutTableAxis& axis, int row, int col) {
    CollapsedBorder winner;
    if (grid.edge_is_spanned(axis, row, col)) return winner;
    auto append = [&](DomElement* element, int side) {
        if (element) winner = layout_table_collapsed_winner(winner, get_boundary_border(element->bound, side));
    };
    int edge = axis.edge(row, col);
    bool at_start = edge == 0;
    bool at_end = edge == axis.edge_count;
    // equal borders keep CSS 2.2 §17.6.2.1 precedence: cell, row, group, column, group, table.
    if (!at_start) append(grid.cell(axis.previous_row(row, col), axis.previous_col(row, col)), axis.previous_side());
    if (!at_end) append(grid.cell(row, col), axis.next_side());
    if (axis.horizontal) {
        if (!at_start) append(grid.rows[row - 1], axis.previous_side());
        if (!at_end) append(grid.rows[row], axis.next_side());
        DomElement* upper = !at_start ? grid.row_groups[row - 1] : nullptr;
        DomElement* lower = !at_end ? grid.row_groups[row] : nullptr;
        if (upper != lower) { append(upper, axis.previous_side()); append(lower, axis.next_side()); }
        if (at_start || at_end) {
            CssBoxSide side = axis.table_side(at_start);
            append(grid.columns[col], side);
            append(grid.column_groups[col], side);
        }
    } else {
        if (at_start || at_end) {
            CssBoxSide side = axis.table_side(at_start);
            append(grid.rows[row], side);
            append(grid.row_groups[row], side);
        }
        if (!at_start) append(grid.columns[col - 1], axis.previous_side());
        if (!at_end) append(grid.columns[col], axis.next_side());
        DomElement* left = !at_start ? grid.column_groups[col - 1] : nullptr;
        DomElement* right = !at_end ? grid.column_groups[col] : nullptr;
        if (left != right) { append(left, axis.previous_side()); append(right, axis.next_side()); }
    }
    if (at_start) append(grid.table, axis.table_side(true));
    if (at_end) append(grid.table, axis.table_side(false));
    return winner;
}

void layout_table_resolve_collapsed_borders(LayoutContext* lycon, ViewTable* table, TableMetadata* meta) {
    if (!table || !meta || !table->table_storage()->border_collapse) return;
    ScratchScope scope(&lycon->scratch);
    LayoutTableBorderGrid grid = table_used_border_grid_create(&scope, table, meta);
    if (!grid.cells) return;
    auto resolve_axis = [&](bool horizontal) {
        LayoutTableAxis axis = layout_table_border_axis(
            table, meta->row_count, meta->column_count, horizontal);
        for (int edge = 0; edge <= axis.edge_count; edge++) {
            for (int slot = 0; slot < axis.slot_count; slot++) {
                int row = axis.row(edge, slot);
                int col = axis.col(edge, slot);
                CollapsedBorder winner = layout_table_collapsed_edge(grid, axis, row, col);
                apply_collapsed_border_pair(lycon, grid, winner, axis, row, col);
            }
        }
    };
    resolve_axis(true);
    resolve_axis(false);
    table_update_collapsed_edge(table, meta, grid, true, true);
    table_update_collapsed_edge(table, meta, grid, true, false);
    table_update_collapsed_edge(table, meta, grid, false, true);
    table_update_collapsed_edge(table, meta, grid, false, false);
}
