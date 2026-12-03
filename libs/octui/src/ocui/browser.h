/* The desktop's browser, for the pages a terminal cannot show: a sign-in, the
 * account's own. */
#ifndef OCUI_BROWSER_H
#define OCUI_BROWSER_H

/* Hands a URL to the desktop's browser, if there is one. No shell is involved:
 * the URL is one argument to the platform's opener, whatever it contains. */
void ocui_browser_open(const char *url);

#endif /* OCUI_BROWSER_H */
