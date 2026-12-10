#include "screens/set_metadata.hpp"
#include "app.hpp"
#include <ftxui/component/component.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>

using namespace ftxui;

ftxui::Component make_set_metadata_screen(AppState& state)
{
    auto name_input   = Input(&state.meta_name_text, "Quiz name...");
    auto author_input = Input(&state.meta_author_text, "Author...");
    auto grade_input  = Input(&state.meta_grade_text, "e.g. 1 + 9 * s / n (blank = s/n)");

    auto save_btn = Button(" Save ", [&] {
        if (auto err = validate_grade(state.meta_grade_text))
        {
            state.status_message = "Error: " + *err;
            return;
        }
        int tf = state.target_file;
        if (tf >= 0 && tf < static_cast<int>(state.loaded_files.size()))
        {
            auto& lf = state.loaded_files[tf];
            lf.name   = state.meta_name_text;
            lf.author = state.meta_author_text;
            lf.grade  = state.meta_grade_text;
            if (tf == 0)
            {
                state.quiz_name   = state.meta_name_text;
                state.quiz_author = state.meta_author_text;
                state.quiz_grade  = state.meta_grade_text;
            }
        }
        else
        {
            state.quiz_name   = state.meta_name_text;
            state.quiz_author = state.meta_author_text;
            state.quiz_grade  = state.meta_grade_text;
        }
        state.status_message = "Metadata updated.";
        state.current_screen = AppScreen::MENU;
    }, ButtonOption::Simple());

    auto cancel_btn = Button(" Cancel ", [&] {
        state.return_to_menu();
    }, ButtonOption::Simple());

    auto action_row = Container::Horizontal({save_btn, cancel_btn});

    auto inner = Container::Vertical({name_input, author_input, grade_input, action_row});

    auto component = CatchEvent(inner, [&](Event event) {
        if (event == Event::Escape)
        {
            state.return_to_menu();
            return true;
        }
        return false;
    });

    return Renderer(component, [&, name_input, author_input, grade_input, save_btn, cancel_btn] {
        Elements body;
        body.push_back(text(""));
        body.push_back(text(" Set Author and Name ") | bold | center);
        body.push_back(text(""));
        body.push_back(separator() | color(Color::GrayDark));

        body.push_back(text(""));
        body.push_back(text(" Quiz Name") | dim);
        body.push_back(name_input->Render() | borderRounded);

        body.push_back(text(""));
        body.push_back(text(" Author") | dim);
        body.push_back(author_input->Render() | borderRounded);

        body.push_back(text(""));
        body.push_back(text(" Grade (s = score, n = questions)") | dim);
        body.push_back(grade_input->Render() | borderRounded);

        body.push_back(text(""));
        body.push_back(separator() | color(Color::GrayDark));
        body.push_back(text(""));
        body.push_back(hbox({
            filler(),
            save_btn->Render() | color(Color::Green),
            text("    "),
            cancel_btn->Render() | color(Color::RedLight),
            filler(),
        }));

        if (!state.status_message.empty())
        {
            body.push_back(text(""));
            body.push_back(text(" " + state.status_message) | color(Color::Yellow));
        }

        body.push_back(text(""));
        body.push_back(separator() | color(Color::GrayDark));
        body.push_back(text(" Tab switch fields  Enter in button saves  Esc cancel ") | dim | center);

        return vbox(std::move(body)) | vscroll_indicator | frame | flex | borderRounded;
    });
}
