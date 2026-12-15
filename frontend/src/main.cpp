#include <iostream>
#include <string>
#include <memory>
#include <gtk/gtk.h>
#include "keyboard.hpp"
#include "fan.hpp"
#include "about.hpp"
#include "problem.hpp"
#include "socket.hpp"
#include "style.hpp"

class VictusControl
{
public:
	GtkWidget *window;
	GtkWidget *pages;
	GtkWidget *dashboard;
	GtkWidget *menu_button;
	GtkWidget *menu;

	std::shared_ptr<VictusSocketClient> socket_client;
	std::unique_ptr<VictusFanControl> fan_control;
	std::unique_ptr<VictusKeyboardControl> keyboard_control;
	VictusAbout about;
	VictusProblem problem;
	BackendLink shown_link = BackendLink::Unknown;

	explicit VictusControl(GtkApplication *application)
	{
		socket_client = std::make_shared<VictusSocketClient>("/run/victus-control/victus_backend.sock");
		fan_control = std::make_unique<VictusFanControl>(socket_client);
		keyboard_control = std::make_unique<VictusKeyboardControl>(socket_client);

		// Tying the window to the application is what makes the process a
		// single instance: a second launch (the OMEN key, the .desktop entry)
		// re-activates this one instead of building a second dashboard.
		window = gtk_application_window_new(application);
		gtk_window_set_title(GTK_WINDOW(window), "VICTUS CONTROL");
		gtk_window_set_default_size(GTK_WINDOW(window), 780, 880);

		// One page with a card per subsystem, rather than tabs: both the
		// keyboard and the fans are visible at once, which is the point of a
		// control panel you glance at.
		dashboard = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
		gtk_widget_set_margin_top(dashboard, 16);
		gtk_widget_set_margin_bottom(dashboard, 16);
		gtk_widget_set_margin_start(dashboard, 16);
		gtk_widget_set_margin_end(dashboard, 16);

		GtkWidget *scroller = gtk_scrolled_window_new();
		gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller),
			GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
		gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), dashboard);

		// Either the cards or what is in the way of showing them, never cards
		// full of blanks. The first page is what a slow backend leaves on show.
		pages = gtk_stack_new();
		GtkWidget *waiting = gtk_label_new("Connecting to the background service…");
		gtk_widget_add_css_class(waiting, "status-line");
		gtk_stack_add_named(GTK_STACK(pages), waiting, "waiting");
		gtk_stack_add_named(GTK_STACK(pages), scroller, "cards");
		gtk_stack_add_named(GTK_STACK(pages), problem.get_page(), "problem");
		gtk_window_set_child(GTK_WINDOW(window), pages);
		// Kept until the destructor: a timer may still fire between the window
		// closing and this object going away.
		g_object_ref(pages);

		add_cards();
		add_menu();

		fan_control->on_link = [this](BackendLink link) { show_link(link); };
		fan_control->on_ready = [this] {
			shown_link = BackendLink::Connected;
			gtk_stack_set_visible_child_name(GTK_STACK(pages), "cards");
		};
		reload();
		// The panel applet may have changed something in the meantime.
		g_signal_connect(window, "notify::is-active", G_CALLBACK(+[](GtkWindow *window, GParamSpec *, gpointer user_data) {
			VictusControl *self = static_cast<VictusControl *>(user_data);
			if (gtk_window_is_active(window) && self->shown_link == BackendLink::Connected)
				self->reload();
		}), this);
	}

	~VictusControl()
	{
		g_object_unref(pages);
	}

	void add_cards()
	{
		GtkWidget *keyboard_page = keyboard_control->get_page();
		GtkWidget *fan_page = fan_control->get_page();

		gtk_widget_add_css_class(keyboard_page, "victus-card");
		gtk_widget_add_css_class(fan_page, "victus-card");

		// Cooling first: "is it getting too hot" is what the window is opened
		// for most, and the answer is at the top of that card.
		gtk_box_append(GTK_BOX(dashboard), fan_page);
		gtk_box_append(GTK_BOX(dashboard), keyboard_page);
	}

	void reload()
	{
		fan_control->reload();
		keyboard_control->reload();
	}

	// The readings are asked for every two seconds, so this also notices a
	// backend that comes back, and everything is read anew then.
	void show_link(BackendLink link)
	{
		if (link == shown_link)
			return;
		shown_link = link;
		if (link == BackendLink::Connected) {
			reload();
			return;
		}
		problem.show(link);
		gtk_stack_set_visible_child_name(GTK_STACK(pages), "problem");
	}

	void add_menu()
	{
		GtkWidget *header_bar = gtk_header_bar_new();
		gtk_window_set_titlebar(GTK_WINDOW(window), header_bar);

		GtkWidget *title_label = gtk_label_new("VICTUS CONTROL");
		gtk_header_bar_set_title_widget(GTK_HEADER_BAR(header_bar), title_label);

		menu_button = gtk_menu_button_new();
		gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(menu_button), "open-menu-symbolic");
		gtk_widget_set_tooltip_text(menu_button, "Menu");
		gtk_header_bar_pack_end(GTK_HEADER_BAR(header_bar), menu_button);

		menu = gtk_popover_new();
		GtkWidget *menu_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
		GtkWidget *about_button = gtk_button_new_with_label("About Victus Control");
		gtk_widget_add_css_class(about_button, "flat");
		g_signal_connect(about_button, "clicked", G_CALLBACK(on_about_clicked), this);

		gtk_box_append(GTK_BOX(menu_box), about_button);
		gtk_popover_set_child(GTK_POPOVER(menu), menu_box);
		gtk_menu_button_set_popover(GTK_MENU_BUTTON(menu_button), menu);

		gtk_header_bar_set_show_title_buttons(GTK_HEADER_BAR(header_bar), TRUE);
	}

	// Shows the dashboard, or raises it if it is already open behind other
	// windows. GtkApplication owns the main loop and quits when the last
	// window closes, so there is no loop to run here.
	void present()
	{
		gtk_window_present(GTK_WINDOW(window));
	}

private:
	static void on_about_clicked(GtkButton *button, gpointer user_data)
	{
		VictusControl *self = static_cast<VictusControl *>(user_data);

		self->about.show_about_window(GTK_WINDOW(self->window));
	}
};

// The name the single-instance lock is taken under, so it must stay stable:
// change it and a running instance stops answering new launches. The .desktop
// file carries a matching StartupWMClass so the shell still pairs the window
// with the launcher.
#define APPLICATION_ID "io.github.batuhan4.victus-control"

namespace {

struct AppState
{
	std::unique_ptr<VictusControl> control;
	bool failed = false;
};

void show_error_dialog(GtkApplication *application, const char *message)
{
	GtkWidget *error_dialog = gtk_message_dialog_new(
		nullptr,
		GTK_DIALOG_DESTROY_WITH_PARENT,
		GTK_MESSAGE_ERROR,
		GTK_BUTTONS_CLOSE,
		"An error occurred: %s",
		message
	);
	gtk_window_set_title(GTK_WINDOW(error_dialog), "Error");

	// Hold the application so it does not exit before the dialog is dismissed;
	// the dialog is not an application window, so it does not keep it alive.
	g_application_hold(G_APPLICATION(application));
	g_signal_connect(error_dialog, "response", G_CALLBACK(+[](GtkDialog *dialog, int, gpointer user_data) {
		gtk_window_destroy(GTK_WINDOW(dialog));
		g_application_release(G_APPLICATION(user_data));
	}), application);

	gtk_widget_set_visible(error_dialog, true);
}

// Runs on the first launch and again on every re-activation, including the one
// the OMEN key triggers by re-running the binary.
void on_activate(GtkApplication *application, gpointer user_data)
{
	AppState *state = static_cast<AppState *>(user_data);

	if (state->failed)
		return;

	if (!state->control) {
		try {
			apply_victus_style();
			state->control = std::make_unique<VictusControl>(application);
		} catch (const std::exception &e) {
			std::cerr << "An unhandled exception occurred: " << e.what() << std::endl;
			state->failed = true;
			show_error_dialog(application, e.what());
			return;
		}
	}

	state->control->present();
}

}  // namespace

int main(int argc, char *argv[])
{
	AppState state;

	GtkApplication *application = gtk_application_new(APPLICATION_ID, G_APPLICATION_DEFAULT_FLAGS);
	g_signal_connect(application, "activate", G_CALLBACK(on_activate), &state);

	int status = g_application_run(G_APPLICATION(application), argc, argv);

	// Tear the window down before GTK shuts down, so the socket client and the
	// control objects are destroyed while their GTK widgets are still valid.
	state.control.reset();
	g_object_unref(application);

	return state.failed ? 1 : status;
}
