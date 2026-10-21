#pragma once

#include "csv_preview.h"
#include "text_preferences.h"
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <optional>
#include <utility>

namespace glance::app
{
    class CsvTableView final
    {
    public:
        using Cell = std::pair<std::size_t, std::size_t>;
        CsvTableView();
        ~CsvTableView();
        winrt::Microsoft::UI::Xaml::Controls::Grid element() const;
        const CsvRows& rows() const;
        void append(CsvRows rows, std::size_t columns);
        void set_preferences(const TextPreferences& preferences);
        void set_search_matches(std::vector<Cell> cells, std::optional<Cell> current);
        void reveal(Cell cell);

    private:
        struct Impl;
        std::shared_ptr<Impl> impl_;
    };
}
