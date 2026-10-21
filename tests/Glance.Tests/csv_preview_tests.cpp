#include "pch.h"
#include "csv_preview.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace
{
    void require(bool condition, const char* message)
    {
        if (!condition) throw std::runtime_error(message);
    }

    struct CsvFixture
    {
        std::filesystem::path path;
        CsvFixture()
        {
            wchar_t directory[MAX_PATH]{}, filename[MAX_PATH]{};
            require(GetTempPathW(MAX_PATH, directory) != 0 && GetTempFileNameW(directory, L"csv", 0, filename) != 0,
                "Create CSV fixture");
            path = filename;
        }
        ~CsvFixture() { DeleteFileW(path.c_str()); }
        void write(std::string_view bytes) const
        {
            std::ofstream file(path, std::ios::binary | std::ios::trunc);
            file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            require(file.good(), "Write CSV fixture");
        }
    };

    glance::app::CsvParseBatch read_all(glance::app::CsvPreviewParser& parser)
    {
        glance::app::CsvParseBatch result;
        for (int i = 0; i < 10000; ++i)
        {
            auto batch = parser.parse_next_batch();
            result.rows.insert(result.rows.end(), batch.rows.begin(), batch.rows.end());
            result.columns = batch.columns;
            if (batch.complete || batch.cancelled)
            {
                result.complete = batch.complete;
                result.failed = batch.failed;
                result.cancelled = batch.cancelled;
                result.truncated = batch.truncated;
                return result;
            }
        }
        throw std::runtime_error("CSV parsing did not complete");
    }
}

int run_csv_preview_tests()
{
    using namespace glance::app;
    try
    {
        CsvFixture file;
        file.write("name,notes,empty\r\n\"a,b\",\"line 1\r\nline 2 \"\"quoted\"\"\",\r\nlast\n");
        CsvPreviewParser quoted(file.path.wstring(), TextEncoding::utf8);
        const auto records = read_all(quoted);
        require(!records.failed && records.rows.size() == 3 && records.columns == 3, "Parse ragged CSV records");
        require(*records.rows[1] == CsvRow{L"a,b", L"line 1\r\nline 2 \"quoted\"", L""},
            "Preserve quoted delimiters, multiline fields, escaped quotes and trailing empty cells");
        require(*records.rows[2] == CsvRow{L"last"}, "Trailing line ending does not create another record");

        std::string wide_field(256 * 1024 - 2, 'x');
        file.write("\"" + wide_field + "\"\"tail\",end\r\nnext,row");
        CsvPreviewParser boundary(file.path.wstring(), TextEncoding::utf8);
        const auto crossed = read_all(boundary);
        require(!crossed.failed && crossed.rows.size() == 2 && (*crossed.rows[0])[0] == std::wstring(wide_field.size(), L'x') + L"\"tail",
            "Escaped quotes retain state across decoder chunks and parser batches");

        file.write("a;b;c\n1;2;3");
        CsvPreviewParser semicolon(file.path.wstring(), TextEncoding::utf8);
        require(read_all(semicolon).columns == 3, "Detect semicolon-delimited CSV");
        file.write("a\tb\n1\t2");
        CsvPreviewParser tab(file.path.wstring(), TextEncoding::utf8);
        require(read_all(tab).columns == 2, "Detect tab-delimited CSV");

        file.write("");
        CsvPreviewParser empty(file.path.wstring(), TextEncoding::utf8);
        const auto nothing = read_all(empty);
        require(!nothing.failed && nothing.rows.empty(), "Empty CSV is a valid empty table");
        file.write("\"unfinished");
        CsvPreviewParser broken(file.path.wstring(), TextEncoding::utf8);
        require(read_all(broken).failed, "Unterminated quoted field is reported");
        file.write("\"closed\"suffix,other");
        CsvPreviewParser suffix(file.path.wstring(), TextEncoding::utf8);
        require(read_all(suffix).failed, "Invalid text after a closing quote is reported");

        const std::wstring unicode = L"\uFEFF名字,值\r\n中文,🙂";
        file.write({reinterpret_cast<const char*>(unicode.data()), unicode.size() * sizeof(wchar_t)});
        CsvPreviewParser utf16(file.path.wstring(), TextEncoding::utf16_le);
        const auto decoded = read_all(utf16);
        require(!decoded.failed && decoded.rows.size() == 2 && *decoded.rows[1] == CsvRow{L"中文", L"🙂"},
            "CSV reuses Unicode decoding and strips the BOM");

        std::string many;
        for (int i = 0; i < 2000; ++i) many += "a,b\n";
        file.write(many);
        CsvPreviewParser progressive(file.path.wstring(), TextEncoding::utf8);
        const auto first = progressive.parse_next_batch();
        require(!first.complete && !first.rows.empty() && first.rows.size() < 2000, "CSV publishes rows before the full file is parsed");
        progressive.cancel();
        const auto cancelled = progressive.parse_next_batch();
        require(cancelled.cancelled && cancelled.rows.empty(), "Cancelled CSV parsing publishes no further records");
        std::cout << "PASS CSV parsing, incremental decoding and cancellation" << std::endl;
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << "FAIL CSV preview: " << error.what() << std::endl;
        return 1;
    }
}
