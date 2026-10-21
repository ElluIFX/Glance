#include "pch.h"
#include "csv_table_view.h"

#include <winrt/Microsoft.UI.Xaml.Controls.Primitives.h>
#include <winrt/Microsoft.UI.Xaml.Markup.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>
#include <algorithm>
#include <array>
#include <map>
#include <set>

namespace glance::app
{
    using namespace winrt;
    using namespace Microsoft::UI::Xaml;
    using namespace Microsoft::UI::Xaml::Controls;
    using namespace Microsoft::UI::Xaml::Controls::Primitives;
    using namespace Microsoft::UI::Xaml::Media;

    struct CsvTableView::Impl : std::enable_shared_from_this<Impl>
    {
        Grid root{nullptr};
        Canvas columns{nullptr};
        Canvas numbers{nullptr};
        Canvas body{nullptr};
        ScrollViewer scroll{nullptr};
        CsvRows rows;
        std::vector<double> x{0.0}, y{0.0};
        std::map<std::size_t, Grid> column_headers, row_headers;
        struct CellVisual { Border border; TextBlock text; };
        std::map<Cell, CellVisual> cells;
        std::set<Cell> matches;
        std::optional<Cell> current;
        std::optional<std::pair<bool, std::size_t>> resizing;
        TextPreferences preferences;
        bool render_pending{};
        bool cells_dirty{true};
        bool layout_dirty{true};
        std::array<std::size_t, 4> visible_range{};
        std::array<double, 4> viewport{};

        void initialize()
        {
            root = Markup::XamlReader::Load(LR"(<Grid xmlns="http://schemas.microsoft.com/winfx/2006/xaml/presentation" xmlns:x="http://schemas.microsoft.com/winfx/2006/xaml" Background="Transparent">
                <Grid.Resources>
                    <Style x:Key="Cell" TargetType="Border">
                        <Setter Property="BorderThickness" Value="0,0,1,1"/>
                        <Setter Property="BorderBrush" Value="{ThemeResource DividerStrokeColorDefaultBrush}"/>
                        <Setter Property="Background" Value="Transparent"/>
                        <Setter Property="Padding" Value="8,4"/>
                    </Style>
                    <Style x:Key="Header" TargetType="Border" BasedOn="{StaticResource Cell}">
                        <Setter Property="Background" Value="{ThemeResource SubtleFillColorSecondaryBrush}"/>
                    </Style>
                    <Style x:Key="Match" TargetType="Border" BasedOn="{StaticResource Cell}">
                        <Setter Property="Background" Value="{ThemeResource SystemFillColorAttentionBackgroundBrush}"/>
                    </Style>
                    <Style x:Key="Current" TargetType="Border" BasedOn="{StaticResource Cell}">
                        <Setter Property="Background" Value="{ThemeResource AccentFillColorDefaultBrush}"/>
                    </Style>
                    <Style x:Key="Text" TargetType="TextBlock">
                        <Setter Property="Foreground" Value="{ThemeResource TextFillColorPrimaryBrush}"/>
                    </Style>
                    <Style x:Key="CurrentText" TargetType="TextBlock" BasedOn="{StaticResource Text}">
                        <Setter Property="Foreground" Value="{ThemeResource TextOnAccentFillColorPrimaryBrush}"/>
                    </Style>
                    <ControlTemplate x:Key="ResizeTemplate" TargetType="Thumb"><Grid Background="Transparent"/></ControlTemplate>
                </Grid.Resources>
                <Grid.RowDefinitions><RowDefinition Height="28"/><RowDefinition Height="*"/></Grid.RowDefinitions>
                <Grid.ColumnDefinitions><ColumnDefinition Width="56"/><ColumnDefinition Width="*"/></Grid.ColumnDefinitions>
                <Border Style="{StaticResource Header}"><TextBlock Text="#" HorizontalAlignment="Center"/></Border>
                <Canvas x:Name="Columns" Grid.Column="1"/>
                <Canvas x:Name="Numbers" Grid.Row="1"/>
                <ScrollViewer x:Name="Scroll" Grid.Row="1" Grid.Column="1" HorizontalScrollMode="Enabled" VerticalScrollMode="Enabled"
                    HorizontalScrollBarVisibility="Auto" VerticalScrollBarVisibility="Auto" ZoomMode="Disabled" IsTabStop="False">
                    <Canvas x:Name="Body" HorizontalAlignment="Left" VerticalAlignment="Top"/>
                </ScrollViewer>
            </Grid>)").as<Grid>();
            columns = root.FindName(L"Columns").as<Canvas>();
            numbers = root.FindName(L"Numbers").as<Canvas>();
            body = root.FindName(L"Body").as<Canvas>();
            scroll = root.FindName(L"Scroll").as<ScrollViewer>();
            const auto weak = weak_from_this();
            scroll.ViewChanged([weak](auto&&, auto&&) { if (auto self = weak.lock()) self->queue_render(); });
            root.SizeChanged([weak](auto&&, auto&&) { if (auto self = weak.lock()) self->queue_render(); });
            root.Loaded([weak](auto&&, auto&&) { if (auto self = weak.lock()) self->queue_render(); });
        }

        Style style(const wchar_t* key) const { return root.Resources().Lookup(box_value(key)).as<Style>(); }

        void queue_render()
        {
            if (render_pending) return;
            render_pending = true;
            const auto weak = weak_from_this();
            if (!root.DispatcherQueue().TryEnqueue([weak] {
                if (auto self = weak.lock()) { self->render_pending = false; self->render(); }
            })) render_pending = false;
        }

        static std::size_t first_visible(const std::vector<double>& offsets, double offset)
        {
            return static_cast<std::size_t>(std::upper_bound(offsets.begin(), offsets.end(), offset) - offsets.begin() - 1);
        }

        static std::wstring column_name(std::size_t index)
        {
            std::wstring result;
            do
            {
                result.insert(result.begin(), static_cast<wchar_t>(L'A' + index % 26));
                if (index < 26) break;
                index = index / 26 - 1;
            } while (true);
            return result;
        }

        Grid header(std::size_t index, bool horizontal)
        {
            auto& headers = horizontal ? column_headers : row_headers;
            if (const auto it = headers.find(index); it != headers.end()) return it->second;
            Grid container;
            Border border;
            border.Style(style(L"Header"));
            TextBlock text;
            text.Style(style(L"Text"));
            text.Text(horizontal ? column_name(index) : std::to_wstring(index + 1));
            text.FontSize(11);
            text.HorizontalAlignment(HorizontalAlignment::Center);
            text.VerticalAlignment(VerticalAlignment::Center);
            text.TextTrimming(TextTrimming::CharacterEllipsis);
            border.Child(text);
            container.Children().Append(border);
            Thumb resize;
            resize.as<IUIElementProtected>().ProtectedCursor(Microsoft::UI::Input::InputSystemCursor::Create(
                horizontal ? Microsoft::UI::Input::InputSystemCursorShape::SizeWestEast
                           : Microsoft::UI::Input::InputSystemCursorShape::SizeNorthSouth));
            resize.IsTabStop(false);
            resize.AllowFocusOnInteraction(false);
            resize.Template(root.Resources().Lookup(box_value(L"ResizeTemplate")).as<ControlTemplate>());
            if (horizontal) { resize.Width(16); resize.HorizontalAlignment(HorizontalAlignment::Right); }
            else { resize.Height(16); resize.VerticalAlignment(VerticalAlignment::Bottom); }
            const auto weak = weak_from_this();
            resize.DragStarted([weak, index, horizontal](auto&&, auto&&) {
                if (auto self = weak.lock()) self->resizing = {{horizontal, index}};
            });
            resize.DragCompleted([weak](auto&&, auto&&) {
                if (auto self = weak.lock()) { self->resizing.reset(); self->queue_render(); }
            });
            resize.DragDelta([weak, index, horizontal](auto&&, DragDeltaEventArgs const& args) {
                if (auto self = weak.lock())
                {
                    auto& offsets = horizontal ? self->x : self->y;
                    const auto previous = offsets[index + 1] - offsets[index];
                    const auto next = std::clamp(previous + (horizontal ? args.HorizontalChange() : args.VerticalChange()),
                        horizontal ? 48.0 : 24.0, horizontal ? 1600.0 : 800.0);
                    for (auto i = index + 1; i < offsets.size(); ++i) offsets[i] += next - previous;
                    self->layout_dirty = true;
                    self->body.Width(self->x.back());
                    self->body.Height(self->y.back());
                    self->queue_render();
                }
            });
            container.Children().Append(resize);
            (horizontal ? columns : numbers).Children().Append(container);
            headers.emplace(index, container);
            return container;
        }

        void update_headers(bool horizontal, std::size_t first, std::size_t last, double offset)
        {
            auto& headers = horizontal ? column_headers : row_headers;
            const auto canvas = horizontal ? columns : numbers;
            const auto& offsets = horizontal ? x : y;
            for (auto it = headers.begin(); it != headers.end();)
            {
                const bool dragging = resizing && resizing->first == horizontal && resizing->second == it->first;
                if ((it->first < first || it->first >= last) && !dragging)
                {
                    std::uint32_t child{};
                    if (canvas.Children().IndexOf(it->second, child)) canvas.Children().RemoveAt(child);
                    it = headers.erase(it);
                }
                else ++it;
            }
            for (auto i = first; i < last; ++i)
            {
                const auto item = header(i, horizontal);
                const auto length = offsets[i + 1] - offsets[i];
                item.Width(horizontal ? length : 56);
                item.Height(horizontal ? 28 : length);
                Canvas::SetLeft(item, horizontal ? offsets[i] - offset : 0);
                Canvas::SetTop(item, horizontal ? 0 : offsets[i] - offset);
                RectangleGeometry clip;
                clip.Rect({0, 0, static_cast<float>(item.Width()), static_cast<float>(item.Height())});
                item.Clip(clip);
            }
        }

        void render()
        {
            if (root.Visibility() != Visibility::Visible) return;
            const auto width = scroll.ViewportWidth(), height = scroll.ViewportHeight();
            if (width <= 0 || height <= 0) return;
            const auto left = std::max(0.0, scroll.HorizontalOffset()), top = std::max(0.0, scroll.VerticalOffset());
            const auto first_column = first_visible(x, left), first_row = first_visible(y, top);
            const auto last_column = std::min(x.size() - 1, first_visible(x, left + width) + 1);
            const auto last_row = std::min(rows.size(), first_visible(y, top + height) + 1);
            const std::array next_range{first_row, last_row, first_column, last_column};
            const std::array next_viewport{left, top, width, height};
            if (!cells_dirty && !layout_dirty && visible_range == next_range && viewport == next_viewport) return;
            visible_range = next_range;
            viewport = next_viewport;
            RectangleGeometry column_clip, row_clip;
            column_clip.Rect({0, 0, static_cast<float>(width), 28});
            row_clip.Rect({0, 0, 56, static_cast<float>(height)});
            columns.Clip(column_clip);
            numbers.Clip(row_clip);
            update_headers(true, first_column, last_column, left);
            update_headers(false, first_row, last_row, top);
            for (auto it = cells.begin(); it != cells.end();)
            {
                const auto [r, c] = it->first;
                if (r < first_row || r >= last_row || c < first_column || c >= last_column)
                {
                    std::uint32_t child{};
                    if (body.Children().IndexOf(it->second.border, child)) body.Children().RemoveAt(child);
                    it = cells.erase(it);
                }
                else ++it;
            }
            for (auto r = first_row; r < last_row; ++r)
            {
                for (auto c = first_column; c < last_column; ++c)
                {
                    const Cell cell{r, c};
                    const bool active = current && *current == cell;
                    const auto [it, added] = cells.try_emplace(cell);
                    auto& [border, text] = it->second;
                    if (added)
                    {
                        text.TextWrapping(TextWrapping::Wrap);
                        text.TextTrimming(TextTrimming::CharacterEllipsis);
                        if (c < rows[r]->size()) text.Text((*rows[r])[c]);
                        border.Child(text);
                        body.Children().Append(border);
                    }
                    if (added || cells_dirty)
                    {
                        border.Style(style(active ? L"Current" : matches.contains(cell) ? L"Match" : L"Cell"));
                        text.Style(style(active ? L"CurrentText" : L"Text"));
                        text.FontFamily(FontFamily(preferences.font_family));
                        text.FontSize(preferences.font_size * 96.0 / 72.0);
                    }
                    border.Width(x[c + 1] - x[c]);
                    border.Height(y[r + 1] - y[r]);
                    Canvas::SetLeft(border, x[c]);
                    Canvas::SetTop(border, y[r]);
                    RectangleGeometry clip;
                    clip.Rect({0, 0, static_cast<float>(border.Width()), static_cast<float>(border.Height())});
                    border.Clip(clip);
                }
            }
            cells_dirty = false;
            layout_dirty = false;
        }
    };

    CsvTableView::CsvTableView() : impl_(std::make_shared<Impl>()) { impl_->initialize(); }
    CsvTableView::~CsvTableView() = default;
    Grid CsvTableView::element() const { return impl_->root; }
    const CsvRows& CsvTableView::rows() const { return impl_->rows; }

    void CsvTableView::append(CsvRows rows, std::size_t columns)
    {
        while (impl_->x.size() <= columns) impl_->x.push_back(impl_->x.back() + 160);
        for (auto& row : rows)
        {
            impl_->rows.push_back(std::move(row));
            impl_->y.push_back(impl_->y.back() + 28);
        }
        impl_->body.Width(impl_->x.back());
        impl_->body.Height(impl_->y.back());
        impl_->queue_render();
    }

    void CsvTableView::set_preferences(const TextPreferences& preferences)
    {
        impl_->preferences = preferences;
        impl_->cells_dirty = true;
        impl_->queue_render();
    }

    void CsvTableView::set_search_matches(std::vector<Cell> cells, std::optional<Cell> current)
    {
        impl_->matches = {cells.begin(), cells.end()};
        impl_->current = current;
        impl_->cells_dirty = true;
        impl_->queue_render();
    }

    void CsvTableView::reveal(Cell cell)
    {
        const auto [row, column] = cell;
        if (row >= impl_->rows.size() || column + 1 >= impl_->x.size()) return;
        auto left = impl_->scroll.HorizontalOffset(), top = impl_->scroll.VerticalOffset();
        const auto width = impl_->scroll.ViewportWidth(), height = impl_->scroll.ViewportHeight();
        if (impl_->x[column] < left || impl_->x[column + 1] > left + width) left = impl_->x[column];
        if (impl_->y[row] < top || impl_->y[row + 1] > top + height) top = impl_->y[row];
        impl_->scroll.ChangeView(box_value(left).as<Windows::Foundation::IReference<double>>(),
            box_value(top).as<Windows::Foundation::IReference<double>>(), nullptr, true);
        impl_->current = cell;
        impl_->cells_dirty = true;
        impl_->queue_render();
    }
}
