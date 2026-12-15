#include "problem.hpp"

#include <algorithm>
#include <grp.h>
#include <unistd.h>
#include <vector>

namespace {

const char *kGroup = "victus";

std::string user_name()
{
	return g_get_user_name();
}

// In the group on paper, while this session started before that.
bool joined_since_login(const struct group *entry)
{
	const std::string user = user_name();
	for (char **member = entry->gr_mem; *member != nullptr; member++) {
		if (user == *member)
			return true;
	}
	return false;
}

// This very process has the group's rights.
bool has_group(const struct group *entry)
{
	std::vector<gid_t> groups(static_cast<size_t>(std::max(0, getgroups(0, nullptr))));
	const int count = getgroups(static_cast<int>(groups.size()), groups.data());
	return getegid() == entry->gr_gid ||
	       std::find(groups.begin(), groups.begin() + std::max(0, count), entry->gr_gid) != groups.begin() + std::max(0, count);
}

GtkWidget *make_paragraph(const char *css_class)
{
	GtkWidget *label = gtk_label_new("");
	gtk_label_set_wrap(GTK_LABEL(label), TRUE);
	gtk_label_set_justify(GTK_LABEL(label), GTK_JUSTIFY_CENTER);
	gtk_label_set_max_width_chars(GTK_LABEL(label), 56);
	gtk_widget_add_css_class(label, css_class);
	return label;
}

} // namespace

VictusProblem::VictusProblem()
{
	page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
	gtk_widget_set_valign(page, GTK_ALIGN_CENTER);
	gtk_widget_set_margin_start(page, 24);
	gtk_widget_set_margin_end(page, 24);
	gtk_widget_set_margin_top(page, 16);
	gtk_widget_set_margin_bottom(page, 16);

	GtkWidget *icon = gtk_image_new_from_icon_name("dialog-warning-symbolic");
	gtk_widget_set_halign(icon, GTK_ALIGN_CENTER);
	gtk_widget_add_css_class(icon, "problem-icon");
	title = make_paragraph("summary-title");
	text = make_paragraph("summary-detail");

	command_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_widget_set_halign(command_row, GTK_ALIGN_CENTER);
	command = gtk_label_new("");
	gtk_label_set_wrap(GTK_LABEL(command), TRUE);
	gtk_widget_add_css_class(command, "command");
	copy_button = gtk_button_new_with_label("Copy");
	gtk_widget_set_tooltip_text(copy_button, "Copy this command to run it in a terminal");
	g_signal_connect(copy_button, "clicked", G_CALLBACK(on_copy_clicked), this);
	gtk_box_append(GTK_BOX(command_row), command);
	gtk_box_append(GTK_BOX(command_row), copy_button);

	after = make_paragraph("status-line");

	for (GtkWidget *child : {icon, title, text, command_row, after})
		gtk_box_append(GTK_BOX(page), child);
}

VictusProblem::~VictusProblem()
{
	if (copied_timer != 0)
		g_source_remove(copied_timer);
}

void VictusProblem::show(BackendLink link)
{
	std::string heading, explanation, fix, next;

	const struct group *entry = getgrnam(kGroup);

	if (link == BackendLink::NoPermission && entry != nullptr && has_group(entry)) {
		heading = "The background service refuses the connection";
		explanation = "You are in the victus group, so the access rights of its socket are wrong. "
		              "Restarting the service sets them anew. Run this command in a terminal:";
		fix = "sudo systemctl restart victus-backend";
		next = "This window connects by itself as soon as the service answers.";
	} else if (link == BackendLink::NoPermission && entry != nullptr && joined_since_login(entry)) {
		heading = "Log out and back in to finish the setup";
		explanation = "You were added to the victus group, but this session started before that.";
	} else if (link == BackendLink::NoPermission) {
		heading = "You do not have access yet";
		explanation = "Only members of the victus group may control the fans and the keyboard. "
		              "Add yourself with this command in a terminal:";
		gchar *quoted_user = g_shell_quote(g_get_user_name());
		fix = std::string("sudo usermod -aG victus -- ") + quoted_user;
		g_free(quoted_user);
		next = "Then log out and back in.";
	} else if (link == BackendLink::NoAnswer) {
		heading = "The background service does not answer";
		explanation = "It is running but has stopped reacting. Restart it with this command in a terminal:";
		fix = "sudo systemctl restart victus-backend";
		next = "This window connects by itself as soon as the service answers.";
	} else {
		heading = "The background service is not running";
		explanation = "Victus Control needs the service victus-backend to read the sensors and to set the "
		              "fans and the keyboard light. Start it with this command in a terminal:";
		fix = "sudo systemctl start victus-backend";
		next = "This window connects by itself as soon as the service runs. If it does not start, "
		       "“journalctl -u victus-backend -n 20” says why.";
	}

	gtk_label_set_text(GTK_LABEL(title), heading.c_str());
	gtk_label_set_text(GTK_LABEL(text), explanation.c_str());
	gtk_label_set_text(GTK_LABEL(command), fix.c_str());
	gtk_label_set_text(GTK_LABEL(after), next.c_str());
	gtk_widget_set_visible(command_row, !fix.empty());
	gtk_widget_set_visible(after, !next.empty());
}

void VictusProblem::on_copy_clicked(GtkButton *button, gpointer data)
{
	VictusProblem *self = static_cast<VictusProblem *>(data);
	gdk_clipboard_set_text(gtk_widget_get_clipboard(GTK_WIDGET(button)),
	                       gtk_label_get_text(GTK_LABEL(self->command)));
	gtk_button_set_label(button, "Copied");

	if (self->copied_timer != 0)
		g_source_remove(self->copied_timer);
	self->copied_timer = g_timeout_add_seconds(2, [](gpointer data) -> gboolean {
		VictusProblem *self = static_cast<VictusProblem *>(data);
		self->copied_timer = 0;
		gtk_button_set_label(GTK_BUTTON(self->copy_button), "Copy");
		return G_SOURCE_REMOVE;
	}, self);
}
