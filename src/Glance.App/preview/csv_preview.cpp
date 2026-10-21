#include "pch.h"
#include "csv_preview.h"

#include <algorithm>
#include <array>
#include <chrono>

namespace glance::app
{
    namespace
    {
        constexpr std::size_t chunk_bytes = 256 * 1024;
        constexpr std::size_t maximum_index_bytes = 256 * 1024 * 1024;

        wchar_t detect_delimiter(std::wstring_view text)
        {
            constexpr std::array candidates{L',', L';', L'\t'};
            std::array<std::size_t, candidates.size()> counts{};
            bool quoted = false;
            for (const auto ch : text)
            {
                if (ch == L'"') quoted = !quoted;
                if (quoted) continue;
                if (ch == L'\r' || ch == L'\n') break;
                for (std::size_t i = 0; i < candidates.size(); ++i)
                    if (ch == candidates[i]) ++counts[i];
            }
            return candidates[static_cast<std::size_t>(std::max_element(counts.begin(), counts.end()) - counts.begin())];
        }
    }

    struct CsvPreviewParser::Impl
    {
        std::wstring path;
        TextEncoding encoding;
        std::atomic_bool cancelled{};
        std::shared_ptr<IncrementalTextReader> reader;
        std::wstring content;
        std::size_t position{};
        std::size_t index_bytes{};
        std::size_t columns{};
        CsvRow row;
        std::wstring field;
        wchar_t delimiter{L','};
        enum class State { start, plain, quoted, quote_end } state{State::start};
        bool initialized{};
        bool more{};
        bool finished{};
        bool failed{};
        bool truncated{};
        bool skip_lf{};
        bool record_started{};

        bool refill()
        {
            while (position == content.size() && !cancelled.load())
            {
                if (initialized && !more) return false;
                auto next = initialized ? load_next_text_preview_chunk(reader, chunk_bytes)
                    : load_text_preview(path, chunk_bytes, encoding);
                if (!next.error.empty()) { failed = true; return false; }
                content = std::move(next.content);
                position = 0;
                reader = std::move(next.reader);
                more = next.has_more;
                if (!initialized) delimiter = detect_delimiter(content);
                initialized = true;
            }
            return !cancelled.load() && position < content.size();
        }

        void end_field()
        {
            index_bytes += sizeof(std::wstring) * 2;
            row.push_back(std::move(field));
            field.clear();
            state = State::start;
        }

        void end_row(CsvParseBatch& batch)
        {
            end_field();
            columns = std::max(columns, row.size());
            index_bytes += sizeof(CsvRow) + 128;
            batch.rows.push_back(std::make_shared<const CsvRow>(std::move(row)));
            row.clear();
            record_started = false;
        }

        CsvParseBatch parse()
        {
            CsvParseBatch batch;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(8);
            std::size_t processed{};
            while (!finished && !cancelled.load())
            {
                if (index_bytes > maximum_index_bytes)
                {
                    truncated = true;
                    finished = true;
                    break;
                }
                if (!refill())
                {
                    if (cancelled.load()) break;
                    if (state == State::quoted) failed = true;
                    if (!failed && record_started) end_row(batch);
                    finished = true;
                    break;
                }
                const auto ch = content[position++];
                if (skip_lf)
                {
                    skip_lf = false;
                    if (ch == L'\n') continue;
                }
                record_started = true;
                if (state == State::quoted)
                {
                    if (ch == L'"') state = State::quote_end;
                    else { field.push_back(ch); index_bytes += sizeof(wchar_t) * 2; }
                }
                else if (state == State::quote_end && ch == L'"')
                {
                    field.push_back(ch);
                    index_bytes += sizeof(wchar_t) * 2;
                    state = State::quoted;
                }
                else if (ch == delimiter) end_field();
                else if (ch == L'\r' || ch == L'\n')
                {
                    end_row(batch);
                    skip_lf = ch == L'\r';
                }
                else if (state == State::start && ch == L'"') state = State::quoted;
                else if (state == State::quote_end || ch == L'"')
                {
                    failed = true;
                    finished = true;
                }
                else
                {
                    field.push_back(ch);
                    index_bytes += sizeof(wchar_t) * 2;
                    state = State::plain;
                }
                if (batch.rows.size() >= 512 || (++processed % 1024 == 0 && std::chrono::steady_clock::now() >= deadline)) break;
            }
            batch.columns = columns;
            batch.complete = finished;
            batch.failed = failed;
            batch.truncated = truncated;
            batch.cancelled = cancelled.load();
            if (finished || batch.cancelled)
            {
                cancel_text_preview_read(reader);
                reader.reset();
                content.clear();
                field.clear();
                row.clear();
            }
            return batch;
        }
    };

    CsvPreviewParser::CsvPreviewParser(std::wstring path, TextEncoding encoding)
        : impl_(std::make_unique<Impl>())
    {
        impl_->path = std::move(path);
        impl_->encoding = encoding;
    }

    CsvPreviewParser::~CsvPreviewParser() = default;
    CsvParseBatch CsvPreviewParser::parse_next_batch() { return impl_->parse(); }
    void CsvPreviewParser::cancel() noexcept { impl_->cancelled.store(true); }
}
