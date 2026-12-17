/* Host-side non-visual checks for the Denial code ported into glasshome.c.
 * No frame is rendered: only parser, notification and layout logic run. */
#define main glasshome_program_main
#include "denial-home/glasshome.c"
#undef main

#include <assert.h>

static void test_exec_parser(void)
{
	App a;
	char out[16][256];
	int n;

	memset(&a, 0, sizeof(a));
	snprintf(a.name, sizeof(a.name), "Terminal");
	snprintf(a.path, sizeof(a.path), "/usr/share/applications/kitty.desktop");

	n = desktop_exec_parse("kitty -e \"echo hi\" --class=%c --file=%U 100%% %i",
			       &a, out, 16);
	assert(n == 6);
	assert(!strcmp(out[0], "kitty"));
	assert(!strcmp(out[1], "-e"));
	assert(!strcmp(out[2], "echo hi"));
	assert(!strcmp(out[3], "--class=Terminal"));
	assert(!strcmp(out[4], "--file="));
	assert(!strcmp(out[5], "100%"));
	n = desktop_exec_parse("sh -c 'a b' %%f %k %%c", &a, out, 16);
	assert(n == 6);
	assert(!strcmp(out[0], "sh"));
	assert(!strcmp(out[1], "-c"));
	assert(!strcmp(out[2], "a b"));
	assert(!strcmp(out[3], "%f"));
	assert(!strcmp(out[4], "/usr/share/applications/kitty.desktop"));
	assert(!strcmp(out[5], "%c"));
}

static void test_notifications(void)
{
	int id1, id2;

	notif_clear_all();
	id1 = notif_add(0, "Telegram", -1, 0, 0, 0, "Title", "Body", "tg", 1, 100);
	id2 = notif_add(0, "Messages", -1, 0, 0, 0, "T2", "B2", "msg", 1, 101);
	assert(id1 > 0 && id2 > id1);
	assert(notif_count() == 2);
	/* Newest first, like Denial's history list. */
	assert(!strcmp(notifs[0].app, "Messages"));
	assert(!strcmp(notifs[1].app, "Telegram"));
	/* Updating by id replaces in place and does not add a card. */
	notif_add(id1, "Telegram", -1, 0, 0, 0, "Updated", "Body", "tg", 1, 102);
	assert(notif_count() == 2);
	assert(!strcmp(notifs[1].title, "Updated"));
	notif_remove_key("msg");
	assert(notif_count() == 1);
	notif_clear_all();
	assert(notif_count() == 0);
}

static void test_low_battery(void)
{
	const char *title;
	const char *body;

	notif_clear_all();
	low_battery_id = 0;
	assert(low_battery_update(25, 0) == 0);
	assert(low_battery_update(14, 0) == 1);
	assert(notif_count() == 1);
	title = notifs[0].title;
	body = notifs[0].body;
	assert(!strcmp(title, "Low battery"));
	assert(strstr(body, "14%"));
	/* 15% warning consumed; a second 14% reading does nothing. */
	assert(low_battery_update(14, 0) == 0);
	/* Crossing 10% replaces the same shell-owned notification. */
	assert(low_battery_update(9, 0) == 1);
	assert(notif_count() == 1);
	assert(!strcmp(notifs[0].title, "Critical battery"));
	/* Charging dismisses it; a later discharge below the already
	 * consumed 10% threshold does not repeat the warning. */
	assert(low_battery_update(9, 1) == 1);
	assert(notif_count() == 0);
	(void)title; (void)body;
}

static void test_utf8_and_pages(void)
{
	int cp;
	const char *p = utf8_next("\xc2\xb7", &cp);

	assert(cp == 0xb7);
	assert(!*p);
	assert(home_page_count() >= 1);
	notif_add(0, "A", -1, 0, 0, 0, "t", "b", "g", 1, 1);
	notif_add(0, "A", -1, 0, 0, 0, "t2", "b2", "g", 1, 2);
	notif_expanded_toggle("g");
	assert(notif_expanded_has("g"));
	notif_clear_all();
	assert(!notif_expanded_has("g"));
}

int main(void)
{
	test_exec_parser();
	test_notifications();
	test_low_battery();
	test_utf8_and_pages();
	puts("glasshome port logic tests passed");
	return 0;
}
