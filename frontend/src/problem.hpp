#ifndef VICTUS_PROBLEM_HPP
#define VICTUS_PROBLEM_HPP

#include <gtk/gtk.h>
#include <string>

#include "socket.hpp"

// The page shown instead of the cards while the backend cannot be reached: what
// is wrong, the command that puts it right, and what happens after that.
class VictusProblem
{
public:
	VictusProblem();
	~VictusProblem();

	GtkWidget *get_page() { return page; }
	void show(BackendLink link);

private:
	GtkWidget *page;
	GtkWidget *title;
	GtkWidget *text;
	GtkWidget *command_row;
	GtkWidget *command;
	GtkWidget *copy_button;
	GtkWidget *after;
	guint copied_timer = 0;

	static void on_copy_clicked(GtkButton *button, gpointer data);
};

#endif // VICTUS_PROBLEM_HPP
