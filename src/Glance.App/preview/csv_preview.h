#pragma once

#include "preview_provider.h"

#include <atomic>
#include <memory>
#include <string>
#include <vector>

namespace glance::app
{
    using CsvRow = std::vector<std::wstring>;
    using CsvRows = std::vector<std::shared_ptr<const CsvRow>>;

    struct CsvParseBatch
    {
        CsvRows rows;
        std::size_t columns{};
        bool complete{};
        bool cancelled{};
        bool failed{};
        bool truncated{};
    };

    class CsvPreviewParser final
    {
    public:
        CsvPreviewParser(std::wstring path, TextEncoding encoding);
        ~CsvPreviewParser();
        CsvParseBatch parse_next_batch();
        void cancel() noexcept;

    private:
        struct Impl;
        std::unique_ptr<Impl> impl_;
    };
}
