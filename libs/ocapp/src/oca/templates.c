/* Channel templates (oca/templates.h). */
#include "oca/templates.h"

static const oca_channel_template TEMPLATES[] = {
    { .name = "Project",
      .topic = "What we're building and by when",
      .description = "Planning, decisions and progress on the project, in one place.",
      .pinned = "*Welcome to the project's channel.*\n"
                "- Say what you are working on, and what is in your way.\n"
                "- Keep each question in its own thread, and write its answer there.\n"
                "- When something is decided, post it here so nobody has to ask.\n"
                "- *Plan* and *Tracker*, beside the tabs above, are placeholders: edit them to point at yours.",
      .bookmarks = { { "Plan", "https://example.com/plan" }, { "Tracker", "https://example.com/tracker" } },
      .n_bookmarks = 2 },
    { .name = "Help requests",
      .topic = "Ask here; whoever knows answers in the thread",
      .description = "Questions, and the people who can answer them.",
      .pinned = "*How to ask*\n"
                "1. Say what you are trying to do.\n"
                "2. Say what happened instead, with the exact words of any error.\n"
                "3. Say what you have tried already.\n"
                "4. Say how soon you need it.\n"
                "Answers go in the thread. When yours is solved, say what fixed it." },
    { .name = "Team",
      .topic = "Our team's day to day",
      .description = "Where the team talks: plans, updates, and who is away.",
      .pinned = "*Team norms*\n"
                "- Tell us when you are away, and who covers for you.\n"
                "- Use threads, so people can follow only what concerns them.\n"
                "- Mention someone when you need them; mention everyone only when it is for everyone.\n"
                "- It is fine to answer tomorrow.\n"
                "Edit this to say how your team works." },
    { .name = "Announcements",
      .topic = "News for everyone here",
      .description = "Announcements from the people who run this channel. Only its managers and admins post.",
      .pinned = "*This channel is for announcements.*\n"
                "Only its managers and admins post here, so it stays short and worth reading.",
      .managers_post = 1 },
    { .name = "Bug triage",
      .topic = "New bugs: reproduce, rank, assign",
      .description = "Where bugs are reported and someone takes each one.",
      .pinned = "*Triage, for each bug*\n"
                "1. *Reproduce it*: the steps, the version, and what you expected.\n"
                "2. *Rank it*: who it affects, and whether there is a way round it.\n"
                "3. *Assign it*: one person's name, or \"not now\" and why.\n"
                "4. *Close the thread*: link the fix when it is out." },
    { .name = "Onboarding",
      .topic = "Welcome! Start with the pinned checklist",
      .description = "For people who have just joined, and those helping them settle in.",
      .pinned = "*Your first week*\n"
                "- Add a photo and say what you do in your profile.\n"
                "- Introduce yourself here.\n"
                "- Find your team's channel and read what is pinned in it.\n"
                "- Meet the people you will work with.\n"
                "- Ask anything here: someone else is wondering too." },
};

const oca_channel_template *oca_channel_template_at(size_t i) {
    return i < sizeof TEMPLATES / sizeof TEMPLATES[0] ? &TEMPLATES[i] : NULL;
}
