#include "pch.h"
#include "MainWindow.xaml.h"
#include "localization.h"

namespace winrt::Glance::App::implementation
{
    using namespace Microsoft::UI::Xaml;

    void MainWindow::start_csv_preview(const std::wstring& path, std::uint64_t generation, glance::app::TextEncoding encoding)
    {
        if (csv_parser_) csv_parser_->cancel();
        csv_table_ = std::make_unique<glance::app::CsvTableView>();
        csv_table_->set_preferences(text_preferences_);
        csv_table_->element().Visibility(csv_table_mode_ ? Visibility::Visible : Visibility::Collapsed);
        CsvTableHost().Children().Clear();
        CsvTableHost().Children().Append(csv_table_->element());
        csv_parse_complete_ = false;
        csv_index_truncated_ = false;
        csv_table_available_ = true;
        csv_columns_ = 0;
        CsvTableButton().IsEnabled(true);
        update_csv_labels();
        schedule_text_search();
        csv_parser_ = std::make_shared<glance::app::CsvPreviewParser>(path, encoding);
        parse_csv_batch_async(csv_parser_, generation);
    }

    fire_and_forget MainWindow::parse_csv_batch_async(std::shared_ptr<glance::app::CsvPreviewParser> parser, std::uint64_t generation)
    {
        const auto weak = get_weak();
        const auto dispatcher = DispatcherQueue();
        glance::app::CsvParseBatch batch;
        try
        {
            co_await resume_background();
            batch = parser->parse_next_batch();
        }
        catch (...) { batch.failed = true; batch.complete = true; }
        try
        {
            dispatcher.TryEnqueue([weak, parser, generation, batch = std::move(batch)]() mutable {
                const auto self = weak.get();
                if (!self || generation != self->content_generation_ || parser != self->csv_parser_)
                {
                    parser->cancel();
                    return;
                }
                if (batch.cancelled) return;
                self->csv_parse_complete_ = batch.complete;
                self->csv_index_truncated_ = batch.truncated;
                self->csv_columns_ = batch.columns;
                const bool changed = !batch.rows.empty();
                if (changed || batch.complete)
                {
                    self->csv_table_->append(std::move(batch.rows), batch.columns);
                    self->update_csv_labels(false);
                    if (self->csv_table_mode_) self->schedule_text_search(true);
                }
                if (batch.failed)
                {
                    self->csv_table_available_ = false;
                    self->CsvTableButton().IsEnabled(false);
                    self->set_csv_table_mode(false);
                    self->show_preview_message(glance::app::localize(L"CsvParseFailed"), Controls::InfoBarSeverity::Warning, true, 5000);
                    return;
                }
                if (batch.truncated) self->show_preview_message(glance::app::localize(L"CsvPreviewLimited"), Controls::InfoBarSeverity::Warning, true, 5000);
                if (!batch.complete) self->parse_csv_batch_async(parser, generation);
            });
        }
        catch (...) { parser->cancel(); }
    }

    void MainWindow::reset_csv_preview() noexcept
    {
        if (csv_parser_) csv_parser_->cancel();
        csv_parser_.reset();
        csv_table_.reset();
        current_text_csv_ = false;
        csv_table_mode_ = false;
        csv_table_available_ = false;
        csv_search_pending_ = false;
        csv_parse_complete_ = false;
        csv_index_truncated_ = false;
        csv_columns_ = 0;
        try
        {
            CsvTableHost().Children().Clear();
            CsvTablePanel().Visibility(Visibility::Collapsed);
            CsvModeButtons().Visibility(Visibility::Collapsed);
        }
        catch (...) {}
    }

    void MainWindow::set_csv_table_mode(bool table)
    {
        const bool searching = TextSearchPanel().Visibility() == Visibility::Visible;
        csv_table_mode_ = current_text_csv_ && csv_table_available_ && table;
        CsvTableButton().IsChecked(csv_table_mode_);
        CsvRawButton().IsChecked(current_text_csv_ && !csv_table_mode_);
        CsvTableButton().FontWeight(csv_table_mode_ ? Windows::UI::Text::FontWeights::SemiBold() : Windows::UI::Text::FontWeights::Normal());
        CsvRawButton().FontWeight(csv_table_mode_ ? Windows::UI::Text::FontWeights::Normal() : Windows::UI::Text::FontWeights::SemiBold());
        CsvTablePanel().Visibility(csv_table_mode_ ? Visibility::Visible : Visibility::Collapsed);
        if (csv_table_)
        {
            csv_table_->element().Visibility(csv_table_mode_ ? Visibility::Visible : Visibility::Collapsed);
            csv_table_->set_preferences(text_preferences_);
        }
        set_text_loading(text_loading_);
        update_text_mode_controls();
        if (!csv_table_mode_) ensure_text_viewport_filled();
        if (searching) open_text_search();
    }

    void MainWindow::update_csv_labels(bool language_changed)
    {
        if (language_changed)
        {
            CsvTableButton().Content(box_value(glance::app::localize(L"CsvTableButton")));
            CsvRawButton().Content(box_value(glance::app::localize(L"JsonRawButton.Content")));
        }
        if (!csv_table_) return;
        CsvStatisticsText().Text(glance::app::localize_format(
            csv_index_truncated_ ? L"CsvStatisticsLimited" : csv_parse_complete_ ? L"CsvStatistics" : L"CsvStatisticsLoading",
            {std::to_wstring(csv_table_->rows().size()), std::to_wstring(csv_columns_)}));
    }

    void MainWindow::update_csv_search_matches()
    {
        if (!csv_table_) return;
        std::vector<glance::app::CsvTableView::Cell> cells;
        for (const auto& hit : text_search_hits_)
            if (hit.csv_column != glance::app::json_no_parent) cells.emplace_back(hit.node_id, hit.csv_column);
        std::optional<glance::app::CsvTableView::Cell> current;
        if (text_search_index_ < text_search_hits_.size())
        {
            const auto& hit = text_search_hits_[text_search_index_];
            if (hit.csv_column != glance::app::json_no_parent) current = {{hit.node_id, hit.csv_column}};
        }
        csv_table_->set_search_matches(std::move(cells), current);
    }

    void MainWindow::CsvTableButton_Click(IInspectable const&, RoutedEventArgs const&) { set_csv_table_mode(true); }
    void MainWindow::CsvRawButton_Click(IInspectable const&, RoutedEventArgs const&) { set_csv_table_mode(false); }
}
