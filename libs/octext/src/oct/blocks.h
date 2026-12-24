/*
 * Block Kit (docs/details/APPS.md §7): an app's description of its UI, read
 * by one parser for the daemon and both clients, as the rich-text scanner is.
 *
 * The daemon reads strictly: a block, element or field it does not know, or a
 * limit passed, refuses the whole and names the place ("blocks[2].elements[0]
 * .text: at most 75 characters"), as Slack's `invalid_blocks` does. A client
 * reads leniently: a block it does not know is kept as OCT_BK_UNKNOWN with its
 * text, which is what it shows.
 *
 * Every block has a text form (oct_blocks_text), what the terminal client shows
 * and what a message's search text and notification say: TUIKIT.md §Blocks.
 * Its interactive elements, in order, are what a person can act on
 * (oct_blocks_choices): the terminal client numbers them.
 */
#ifndef OCT_BLOCKS_H
#define OCT_BLOCKS_H

#include <stddef.h>
#include <stdint.h>

/* Where blocks are: a message, or a view (a modal, or the App Home tab). */
#define OCT_BK_SURFACE_MESSAGE 0
#define OCT_BK_SURFACE_MODAL   1
#define OCT_BK_SURFACE_HOME    2

#define OCT_BK_MAX_MESSAGE   50      /* blocks in a message */
#define OCT_BK_MAX_VIEW      100     /* in a modal or the Home tab */
#define OCT_BK_JSON_MAX      65536u  /* the JSON of a message's blocks or a view, at most */

typedef enum {
    OCT_BK_UNKNOWN = 0,
    OCT_BK_SECTION, OCT_BK_HEADER, OCT_BK_DIVIDER, OCT_BK_CONTEXT, OCT_BK_ACTIONS, OCT_BK_INPUT,
    OCT_BK_IMAGE, OCT_BK_RICH_TEXT, OCT_BK_MARKDOWN, OCT_BK_TABLE, OCT_BK_FILE, OCT_BK_VIDEO,
    OCT_BK_ALERT, OCT_BK_CARD, OCT_BK_CAROUSEL, OCT_BK_CONTAINER, OCT_BK_LAYOUT, OCT_BK_CONTEXT_ACTIONS,
    OCT_BK_DATA_TABLE, OCT_BK_DATA_VIZ, OCT_BK_PLAN, OCT_BK_TASK_CARD
} oct_bk_type;

/* An alert's level; a container's or a layout item's width; a layout item's
 * alignment (0: fill); a layout's grid lines; a task's status. */
enum { OCT_BK_LEVEL_DEFAULT = 0, OCT_BK_LEVEL_INFO, OCT_BK_LEVEL_WARNING, OCT_BK_LEVEL_ERROR, OCT_BK_LEVEL_SUCCESS };
enum { OCT_BK_WIDTH_STANDARD = 0, OCT_BK_WIDTH_NARROW, OCT_BK_WIDTH_WIDE, OCT_BK_WIDTH_FULL };
enum { OCT_BK_ALIGN_FILL = 0, OCT_BK_ALIGN_START, OCT_BK_ALIGN_CENTER, OCT_BK_ALIGN_END };
enum { OCT_BK_GRID_NONE = 0, OCT_BK_GRID_ROWS, OCT_BK_GRID_OUTER };
enum { OCT_BK_TASK_IN_PROGRESS = 0, OCT_BK_TASK_COMPLETE, OCT_BK_TASK_ERROR };
/* A chart's kind. */
enum { OCT_BK_CHART_PIE = 1, OCT_BK_CHART_BAR, OCT_BK_CHART_AREA, OCT_BK_CHART_LINE };

/* Elements. A select is one type with `multi` set for its multi_ form. */
typedef enum {
    OCT_EL_NONE = 0,
    OCT_EL_TEXT,                 /* a context's text: plain_text or mrkdwn */
    OCT_EL_IMAGE,
    OCT_EL_BUTTON,
    OCT_EL_STATIC_SELECT, OCT_EL_EXTERNAL_SELECT, OCT_EL_USERS_SELECT,
    OCT_EL_CONVERSATIONS_SELECT, OCT_EL_CHANNELS_SELECT,
    OCT_EL_OVERFLOW,
    OCT_EL_DATEPICKER, OCT_EL_TIMEPICKER, OCT_EL_DATETIMEPICKER,
    OCT_EL_CHECKBOXES, OCT_EL_RADIO_BUTTONS,
    OCT_EL_PLAIN_TEXT_INPUT, OCT_EL_EMAIL_INPUT, OCT_EL_URL_INPUT, OCT_EL_NUMBER_INPUT,
    OCT_EL_FILE_INPUT,
    OCT_EL_FEEDBACK_BUTTONS,     /* opts[0] the positive button, opts[1] the negative */
    OCT_EL_ICON_BUTTON,          /* `icon` its icon's name, `text` its label */
    OCT_EL_URL_SOURCE,           /* a task's source: `url`, `text` */
    OCT_EL_RICH_TEXT_INPUT       /* its initial value's words in initial[0] */
} oct_el_type;

#define OCT_EL_STYLE_DEFAULT 0
#define OCT_EL_STYLE_PRIMARY 1
#define OCT_EL_STYLE_DANGER  2

typedef struct {
    char *text, *value, *description, *url;   /* url: an overflow option's link */
} oct_bk_option;

/* The confirmation dialog an element may ask before it acts. */
typedef struct {
    char   *title, *text, *confirm, *deny;
    uint8_t danger;
} oct_bk_confirm;

typedef struct {
    uint8_t  type;                  /* OCT_EL_* */
    uint8_t  multi;                 /* a multi_..._select */
    uint8_t  mrkdwn;                /* a text element's */
    uint8_t  multiline, decimal;    /* plain_text_input's; number_input's */
    uint8_t  style;                 /* a button's OCT_EL_STYLE_* */
    char    *action_id;
    char    *text;                  /* a button's label, a text element's text, else the placeholder */
    char    *value, *url;           /* a button's */
    char    *image_url, *alt;       /* an image element's */
    oct_bk_option *opts;            /* option groups are flattened in order */
    size_t   n_opts;
    char   **initial;               /* the initial values: option values, ids, a date, a time, text */
    size_t   n_initial;
    oct_bk_confirm *confirm;        /* or NULL */
    uint32_t min_length, max_length, max_selected, max_files;   /* an external select's min_length: its min_query_length, 3 unnamed */
    char    *min, *max;             /* a number input's bounds, as written; or NULL */
    uint8_t  conversation_filter;   /* a conversations select's include, as bits: 1 public, 2 private, 4 im, 8 mpim */
    uint8_t  disabled;              /* feedback buttons, an icon button, a rich text input */
    char    *icon;                  /* an icon button's icon */
    char   **visible;               /* an icon button's visible_to_user_ids ("U1"...), none: everyone */
    size_t   n_visible;
} oct_bk_el;

/* A chart (data_visualization): its categories left to right, and each
 * series' value for each, in that order. A pie is one series, its
 * segments the categories. */
typedef struct {
    char   *name;
    double *v;                      /* n_cats values */
} oct_bk_series;
typedef struct {
    uint8_t        kind;            /* OCT_BK_CHART_* */
    char         **cats;
    size_t         n_cats;
    oct_bk_series *series;
    size_t         n_series;
    char          *x_label, *y_label;
} oct_bk_chart;

/* A task (a task card's, or one of a plan's). */
typedef struct {
    char      *id, *title, *details, *output;   /* details, output: rich text's words */
    uint8_t    status, hide_title;              /* OCT_BK_TASK_* */
    char      *icon;                            /* a Slack icon's name */
    oct_bk_el *sources;                         /* OCT_EL_URL_SOURCE each */
    size_t     n_sources;
} oct_bk_task;

typedef struct oct_bk_block_s {
    uint8_t    type;                /* OCT_BK_* */
    char      *raw_type;            /* the type as written: what an unknown block says it is */
    char      *block_id;
    char      *text;                /* section, header, markdown; rich_text's words; image's and video's title */
    uint8_t    mrkdwn;
    char     **fields;              /* a section's */
    size_t     n_fields;
    uint32_t   fields_mrkdwn;       /* bit i: field i is mrkdwn */
    oct_bk_el *accessory;           /* a section's, or NULL */
    oct_bk_el *els;                 /* a context's, an actions', an input's one */
    size_t     n_els;
    char      *label, *hint;        /* an input's */
    uint8_t    optional, dispatch_action;
    char      *image_url, *alt;     /* an image's; a video's thumbnail */
    char      *url;                 /* a video's address; a file's external_id */
    char    ***cells;               /* a table's and a data table's: rows of cols, each the cell's text */
    size_t     rows, cols;
    /* A data table's: a cell's number when it is raw_number (has_num), and
     * the element of an action cell (its index in els, else -1), each rows*cols. */
    double    *nums;
    uint8_t   *has_num;
    int       *cell_el;
    uint32_t   page_size, row_header;
    /* An alert's level; a card's and a container's title, subtitle and
     * subtext (text: a card's body, an alert's words); their icon (an image's
     * address, or a Slack icon's name in icon_name). */
    uint8_t    level;
    char      *title, *subtitle, *subtext, *icon_url, *icon_name;
    uint8_t    title_mrkdwn, subtitle_mrkdwn, subtext_mrkdwn;
    /* A container's: width, collapsing, the line under its header. A
     * layout's: label shown, grid lines. A layout item's (a kid of a
     * layout): its row, width and alignment. */
    uint8_t    width, collapsible, collapsed, header_divider;
    uint8_t    label_visible, grid_lines;
    uint8_t    row, align;
    /* Blocks inside: a container's children, a carousel's cards, a
     * layout's items row by row. */
    struct oct_bk_block_s *kids;
    size_t     n_kids;
    oct_bk_chart *chart;            /* a data visualization's */
    oct_bk_task  *tasks;            /* a plan's, or a task card's one */
    size_t        n_tasks;
} oct_bk_block;

typedef struct {
    oct_bk_block *b;
    size_t        n;
} oct_bk_doc;

/* A view: a modal (title, submit, close, blocks, private_metadata) or the
 * App Home tab. */
#define OCT_BK_VIEW_MODAL 1
#define OCT_BK_VIEW_HOME  2
typedef struct {
    uint8_t    type;
    char      *title, *submit, *close, *callback_id, *private_metadata, *external_id;
    uint8_t    clear_on_close, notify_on_close;
    oct_bk_doc doc;
} oct_bk_view;

/* Read the JSON array `js` (len bytes) of blocks for `surface`. `strict` for
 * the daemon. 0 with `out` filled, or -1 with what is wrong in `err`. */
int  oct_blocks_parse(const char *js, size_t len, int surface, int strict, oct_bk_doc *out, char *err, size_t cap);
void oct_blocks_free(oct_bk_doc *d);
/* Read a view object. */
int  oct_blocks_view_parse(const char *js, size_t len, int strict, oct_bk_view *out, char *err, size_t cap);
void oct_blocks_view_free(oct_bk_view *v);

/* The text form of the whole (heap; "" for none), one line or more a block,
 * each line ending "\n"; and of one block, and one element. NULL only when
 * memory runs out. */
char *oct_blocks_text(const oct_bk_doc *d);
char *oct_blocks_block_text(const oct_bk_block *b);
char *oct_blocks_el_text(const oct_bk_el *e);

/* Slack's mrkdwn in the message format (MARKDOWN.md): `<url|label>` a labelled
 * link, `<url>` the address, `<!here>` and its kind `@here`, `<#C1|name>`
 * `#name`, and `&amp;` `&lt;` `&gt;` their characters; the rest, the same
 * already. Heap; NULL only when memory runs out. */
char *oct_blocks_mrkdwn(const char *s);

/* A datetimepicker's value (Unix seconds, as text) as "YYYY-MM-DD HH:MM UTC";
 * what is no such number, as it is. */
void oct_blocks_datetime_text(const char *secs, char *out, size_t cap);

/* What a person can act on, in order: block `block`'s element `el` (-1 its
 * accessory), and the element. How many, up to `cap`. */
typedef struct {
    size_t           block;
    int              el;
    const oct_bk_el *e;
} oct_bk_choice;
size_t oct_blocks_choices(const oct_bk_doc *d, oct_bk_choice *out, size_t cap);

/* Blocks as they are given back (conversations.history and the rest): as
 * sent, but every layout block without a `fallback` given `"fallback":[]`,
 * as Slack gives one back. Heap; NULL when `json` is not JSON. */
char *oct_blocks_read_back(const char *json, size_t len);

/* Element `el` of top-level block `block`: -1 its accessory, else its
 * elements in order. A block holding others (container, carousel, layout)
 * counts every element inside it in reading order instead, each nested
 * block's accessory first, then its elements (a card's buttons, a data
 * table's action cells). The innermost block holding it in `holder` (may
 * be NULL). NULL when there is none. How many a top-level block has, in
 * that count: oct_blocks_n_els. */
const oct_bk_el *oct_blocks_el_at(const oct_bk_doc *d, size_t block, int el, const oct_bk_block **holder);
size_t oct_blocks_n_els(const oct_bk_block *b);

/* An element that acts on a click or a pick (a button, a select, an overflow,
 * a picker, checkboxes, radio buttons): 1; text inputs and the rest 0. */
int oct_blocks_el_interactive(const oct_bk_el *e);
/* Names, as Slack writes them. */
const char *oct_blocks_type_name(int type);
const char *oct_blocks_el_name(const oct_bk_el *e);

/* An app's answer to a block_suggestion (APPS.md §7.4): an object with
 * `options`, or `option_groups` each with its own, up to 100 in all; none is
 * an answer too. Read into `out`'s opts (a static select's, groups
 * flattened in order). 0, or -1 with what is wrong in `err`. Free with
 * oct_blocks_el_free. */
#define OCT_BK_OPTIONS_MAX 100
int  oct_blocks_options_parse(const char *js, size_t len, int strict, oct_bk_el *out, char *err, size_t cap);
void oct_blocks_el_free(oct_bk_el *e);

/* Values as a person sets them, shared by both clients. Whether option `k`
 * of `e` is chosen, by `value` (values one a line) or else its initial ones. */
int oct_blocks_chosen(const oct_bk_el *e, const char *value, size_t k);
/* `value` with option `opt` of `e` taken: the one value of a single choice,
 * or a multi-select's or checkboxes' values with it added or taken away
 * (heap; values one a line, in the options' order). */
char *oct_blocks_toggle(const oct_bk_el *e, const char *value, int opt);
/* What a prompt asks for `e`: "Date (YYYY-MM-DD)", "Time (HH:MM)", ... */
const char *oct_blocks_prompt(const oct_bk_el *e);
/* The typed `in` as `e`'s value, in `out`: a date as YYYY-MM-DD, a time as
 * HH:MM, a date and time as Unix seconds (read in UTC offset `tz_min`
 * minutes east), a number within its bounds, an email or an https address
 * that look like one, text within its lengths. 0, or -1 with why in `err`. */
int oct_blocks_answer(const oct_bk_el *e, const char *in, int tz_min, char *out, size_t cap, char *err, size_t ecap);
/* A view's errors (`json`, an object of block_id to message; the key "" the
 * whole view's) as lines to show: "<the input's label>: <message>", or the
 * message alone. How many, at most `cap`. */
int oct_blocks_errors(const char *json, const oct_bk_doc *d, char (*lines)[200], int cap);

#endif /* OCT_BLOCKS_H */
