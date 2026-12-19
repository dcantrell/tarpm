/*
 * Copyright The tarpm Project Authors
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/**
 * @file
 * @brief The changelog array.
 *
 * RPM keeps the changelog in three parallel tag arrays.  We gather
 * them in to one entry per changelog block on the way out and take
 * them back apart on the way in.
 */

#include <string.h>
#include <err.h>
#include <errno.h>
#include <time.h>
#include <arpa/inet.h>
#include <locale.h>
#include <rpm/header.h>
#include <json.h>

#include "tarpm.h"

/*
 * Convert Unix timestamp to RPM changelog date format in the C locale
 * cee the caller made.  Returns allocated string like "Wed Jul 29
 * 2020" or NULL without a locale.  Caller must free.
 */
static char *
timestamp_to_changelog_date(uint32_t timestamp, locale_t cee)
{
    struct tm tm_info;
    char *result = NULL;

    if (cee == (locale_t) 0) {
        return NULL;
    }

    if (!tarpm_gmtime((int64_t) timestamp, &tm_info)) {
        return NULL;
    }

    result = xalloc(64);

    /* the short form reads back as noon UTC, so anything else needs the time */
    if (tm_info.tm_hour == 12 && tm_info.tm_min == 0 && tm_info.tm_sec == 0) {
        strftime_l(result, 64, "%a %b %d %Y", &tm_info, cee);
    } else {
        strftime_l(result, 64, "%a %b %d %H:%M:%S UTC %Y", &tm_info, cee);
    }

    return result;
}

/*
 * strptime() in the C locale.  The day and month names in a changelog
 * date are English whatever locale the user runs in, so "%a" and "%b"
 * have to be read in the C locale.  We switch only around the call so
 * our warnings still come out in the language of the user.  With no
 * cee we fall back to the current locale.
 */
static char *
c_strptime(const char *s, const char *format, struct tm *tm, locale_t cee)
{
    char *result = NULL;
    locale_t old = (locale_t) 0;

    if (cee == (locale_t) 0) {
        return strptime(s, format, tm);
    }

    old = uselocale(cee);
    result = strptime(s, format, tm);

    if (old != (locale_t) 0) {
        uselocale(old);
    }

    return result;
}

/*
 * Parse RPM changelog date format back to Unix timestamp.
 * Input formats:
 *   - Original (4 words): "Wed Jul 29 2020"
 *   - Extended (6 words): "Thu Oct 6 06:48:39 CEST 2016"
 * Stores the Unix timestamp in timestamp and returns 0, or returns -1
 * if the date cannot be parsed.
 * Note: Original format sets time to noon (12:00:00 UTC) to match RPM
 * convention.  Extended format uses the specified time and timezone.
 */
static int
changelog_date_to_timestamp(const char *changelog_date, locale_t cee, uint32_t *timestamp)
{
    struct tm tm_info = {0};
    int64_t t = 0;
    char *result = NULL;
    char *tz_start = NULL;
    char *year_start = NULL;
    char tz_name[32] = {0};
    char *saved_tz = NULL;
    int year = 0;
    size_t tz_len = 0;
    char *endptr = NULL;
    long year_long = 0;

    if (changelog_date == NULL) {
        return -1;
    }

    /* Try extended format first: "Day Mon DD HH:MM:SS TZ YYYY" */
    result = c_strptime(changelog_date, "%a %b %d %H:%M:%S", &tm_info, cee);

    if (result != NULL) {
        /* Extended format - need to handle timezone and year */
        tz_start = result;

        /* Skip whitespace to timezone */
        while (*tz_start == ' ' || *tz_start == '\t') {
            tz_start++;
        }

        /* Find end of timezone (start of year) */
        year_start = tz_start;

        while (*year_start && *year_start != ' ' && *year_start != '\t') {
            year_start++;
        }

        /* Extract timezone name */
        if (year_start > tz_start) {
            tz_len = year_start - tz_start;

            if (tz_len < sizeof(tz_name)) {
                memcpy(tz_name, tz_start, tz_len);
                tz_name[tz_len] = '\0';
            }
        }

        /* Skip whitespace to year */
        while (*year_start == ' ' || *year_start == '\t') {
            year_start++;
        }

        /* Parse year */
        errno = 0;
        year_long = strtol(year_start, &endptr, 10);

        if (errno != 0 || endptr == year_start || year_long < 1990 || year_long >= 3000) {
            return -1;
        }

        year = (int) year_long;

        tm_info.tm_year = year - 1900;

        /* Set timezone and convert */
        saved_tz = getenv("TZ");

        if (saved_tz != NULL) {
            saved_tz = xstrdup(saved_tz);
        }

        if (tz_name[0] != '\0') {
            setenv("TZ", tz_name, 1);
        }

        tzset();

        /*
         * Unrecognized timezone names fallback to UTC.  Warn the user.
         */
        if (tz_name[0] != '\0' && timezone == 0 && tzname[1][0] == '\0') {
            warnx(_("*** unknown time zone \"%s\" in changelog date \"%s\", using UTC"), tz_name, changelog_date);
        }

        /*
         * Let mktime() figure out whether daylight saving time
         * applies to the timestamp, which we get by setting tm_isdst
         * to -1.
         */
        tm_info.tm_isdst = -1;

        /*
         * This path reads a local time, so we need mktime() and the
         * time zone rules it carries.  Times past 2038 need a 64 bit
         * time_t here.
         */
        t = (int64_t) mktime(&tm_info);

        /* Restore original timezone */
        if (saved_tz != NULL) {
            setenv("TZ", saved_tz, 1);
            free(saved_tz);
        } else {
            unsetenv("TZ");
        }

        tzset();
    } else {
        /* Try original format: "Day Mon DD YYYY" */
        memset(&tm_info, 0, sizeof(tm_info));

        if (c_strptime(changelog_date, "%a %b %d %Y", &tm_info, cee) == NULL) {
            return -1;
        }

        /* Set time to noon (12:00:00) to match RPM changelog convention */
        tm_info.tm_hour = 12;
        tm_info.tm_min = 0;
        tm_info.tm_sec = 0;

        /* Original format is always UTC */
        t = tarpm_timegm(&tm_info);
    }

    if (t == -1) {
        return -1;
    }

    *timestamp = (uint32_t) t;
    return 0;
}

/*
 * Split text on newlines into a JSON array.  Blank lines are kept so
 * join_changelog_text() gives back the same text.
 * Returns allocated json_object array.  Caller must free.
 */
static struct json_object *
split_changelog_text(const char *text)
{
    struct json_object *lines = NULL;
    char *copy = NULL;
    char *line = NULL;
    char *sp = NULL;

    if (text == NULL || *text == '\0') {
        return json_object_new_array();
    }

    lines = json_object_new_array();
    copy = xstrdup(text);
    sp = copy;

    while ((line = strsep(&sp, "\n")) != NULL) {
        json_object_array_add(lines, json_object_new_string(line));
    }

    free(copy);
    return lines;
}

/*
 * Join JSON array of strings into text with newlines.  A null is
 * empty text.  Returns allocated string or NULL if lines is not an
 * array or a line is not a string.  Caller must free.
 */
static char *
join_changelog_text(struct json_object *lines)
{
    size_t i = 0;
    size_t len = 0;
    size_t total_len = 0;
    char *result = NULL;
    char *pos = NULL;
    struct json_object *line = NULL;
    const char *ls = NULL;

    if (lines == NULL) {
        return xstrdup("");
    }

    /* a bare string would otherwise become empty text */
    if (json_object_get_type(lines) != json_type_array) {
        return NULL;
    }

    len = json_object_array_length(lines);

    if (len == 0) {
        return xstrdup("");
    }

    /* Calculate total length needed */
    for (i = 0; i < len; i++) {
        line = json_object_array_get_idx(lines, i);

        if (json_object_get_type(line) != json_type_string) {
            return NULL;
        }

        total_len += strlen(json_object_get_string(line)) + 1;
    }

    result = xalloc(total_len + 1);
    pos = result;

    for (i = 0; i < len; i++) {
        line = json_object_array_get_idx(lines, i);
        ls = json_object_get_string(line);

        strcpy(pos, ls);
        pos += strlen(ls);

        if (i < len - 1) {
            *pos = '\n';
            pos++;
        }
    }

    *pos = '\0';
    return result;
}

/* Cleanup function called by generate_changelog. */
static void
free_changelog_parts(uint32_t *times, char** names, uint32_t nnames, char **texts, uint32_t ntexts)
{
    uint32_t i = 0;

    free(times);

    if (names != NULL) {
        for (i = 0; i < nnames; i++) {
            free(names[i]);
        }

        free(names);
    }

    if (texts != NULL) {
        for (i = 0; i < ntexts; i++) {
            free(texts[i]);
        }

        free(texts);
    }

    return;
}

/*
 * Build the changelog array from raw header data.
 * Returns a JSON array of changelog entries, or NULL if no changelog found.
 */
struct json_object *
generate_changelog(const struct rpmhdr *hdr, const struct rpmhdrinfo *hdrinfo)
{
    uint32_t i = 0;
    uint32_t j = 0;
    uint32_t tag = 0;
    uint32_t offset = 0;
    uint32_t count = 0;
    rpmTagType datatype = 0;
    struct rpmhdrentry *hdrentry = NULL;
    uint8_t *data = NULL;
    struct json_object *changelog = NULL;
    struct json_object *entry = NULL;
    uint32_t *times = NULL;
    uint32_t ntimes = 0;
    char **names = NULL;
    uint32_t nnames = 0;
    char **texts = NULL;
    uint32_t ntexts = 0;
    uint8_t *p = NULL;
    uint32_t time_val = 0;
    char *changelog_date = NULL;
    struct json_object *lines = NULL;
    locale_t cee = (locale_t) 0;

    if (hdr == NULL || hdrinfo == NULL) {
        return NULL;
    }

    hdrentry = hdrinfo->estart;

    /* First pass: collect the three changelog arrays */
    for (i = 0; i < hdr->nentries; i++) {
        tag = ntohl(hdrentry[i].tag);
        offset = ntohl(hdrentry[i].offset);
        datatype = ntohl(hdrentry[i].type);
        count = ntohl(hdrentry[i].count);
        data = hdrinfo->datastart + offset;

        /* rpm reads the first of a tag that appears twice, so we do too */
        if (tag == RPMTAG_CHANGELOGTIME && datatype == RPM_INT32_TYPE && times == NULL) {
            ntimes = count;
            times = xalloc(count * sizeof(uint32_t));
            p = data;

            for (j = 0; j < count; j++) {
                memcpy(&time_val, p, sizeof(uint32_t));
                times[j] = ntohl(time_val);
                p += sizeof(uint32_t);
            }
        } else if (tag == RPMTAG_CHANGELOGNAME && datatype == RPM_STRING_ARRAY_TYPE && names == NULL) {
            nnames = count;
            names = xalloc(count * sizeof(char *));
            p = data;

            for (j = 0; j < count; j++) {
                names[j] = xstrdup((char *) p);
                p += strlen((char *) p) + 1;
            }
        } else if (tag == RPMTAG_CHANGELOGTEXT && datatype == RPM_STRING_ARRAY_TYPE && texts == NULL) {
            ntexts = count;
            texts = xalloc(count * sizeof(char *));
            p = data;

            for (j = 0; j < count; j++) {
                texts[j] = xstrdup((char *) p);
                p += strlen((char *) p) + 1;
            }
        }
    }

    /* No changelog found */
    if (times == NULL || names == NULL || texts == NULL) {
        free_changelog_parts(times, names, nnames, texts, ntexts);
        return NULL;
    }

    /* Verify all arrays have the same length */
    if (ntimes != nnames || ntimes != ntexts) {
        warnx(_("*** changelog arrays have mismatched lengths"));
        free_changelog_parts(times, names, nnames, texts, ntexts);
        return NULL;
    }

    /* every date is written in the C locale, so we make it once */
    errno = 0;
    cee = newlocale(LC_TIME_MASK, "C", (locale_t) 0);

    if (cee == (locale_t) 0) {
        warn("newlocale");
    }

    /* Build the changelog array */
    changelog = json_object_new_array();

    for (j = 0; j < ntimes; j++) {
        entry = json_object_new_object();

        /* Add timestamp */
        changelog_date = timestamp_to_changelog_date(times[j], cee);

        if (changelog_date != NULL) {
            json_object_object_add(entry, "timestamp", json_object_new_string(changelog_date));
            free(changelog_date);
        }

        /* Add name */
        json_object_object_add(entry, "name", json_object_new_string(names[j]));

        /* Add text array (split on newlines) */
        lines = split_changelog_text(texts[j]);
        json_object_object_add(entry, "text", lines);

        json_object_array_add(changelog, entry);
    }

    /* Cleanup */
    free_changelog_parts(times, names, nnames, texts, ntexts);

    if (cee != (locale_t) 0) {
        freelocale(cee);
    }

    return changelog;
}

/* Cleanup function called by add_changelog_tags. */
static void
free_changelog_arrays(struct json_object *times, struct json_object *names, struct json_object *texts)
{
    json_object_put(times);
    json_object_put(names);
    json_object_put(texts);

    return;
}

/*
 * Reconstruct the three changelog tag entries from the changelog array.
 * Adds the three tag entries to the provided tags array.
 * Returns 0 on success or -1 if an entry carries a date that cannot be
 * read, which would otherwise land in the package as 1 Jan 1970.
 */
int
add_changelog_tags(struct json_object *tags, struct json_object *changelog)
{
    size_t i = 0;
    size_t count = 0;
    struct json_object *entry = NULL;
    struct json_object *obj = NULL;
    struct json_object *times = NULL;
    struct json_object *names = NULL;
    struct json_object *texts = NULL;
    const char *s = NULL;
    const char *name = NULL;
    uint32_t timestamp = 0;
    char *changelog_text = NULL;
    locale_t cee = (locale_t) 0;
    int r = 0;

    if (tags == NULL || changelog == NULL) {
        return 0;
    }

    if (json_object_get_type(changelog) != json_type_array) {
        return 0;
    }

    count = json_object_array_length(changelog);

    if (count == 0) {
        return 0;
    }

    /* changelog dates are written in the C locale, so we read them in it */
    errno = 0;
    cee = newlocale(LC_TIME_MASK, "C", (locale_t) 0);

    if (cee == (locale_t) 0) {
        warn("newlocale");
    }

    /* Create the three arrays */
    times = json_object_new_array();
    names = json_object_new_array();
    texts = json_object_new_array();

    /* Process each changelog entry */
    for (i = 0; i < count; i++) {
        timestamp = 0;
        name = NULL;
        changelog_text = NULL;

        entry = json_object_array_get_idx(changelog, i);

        if (entry == NULL) {
            continue;
        }

        /*
         * Convert timestamp back to Unix time.  Unreadable or missing
         * timestamps are fatal, so tell the user.
         */
        if (!json_object_object_get_ex(entry, "timestamp", &obj)) {
            warnx(_("*** changelog entry %zu carries no timestamp"), i);
            free_changelog_arrays(times, names, texts);
            r = -1;
            goto cleanup;
        }

        s = json_object_get_string(obj);

        if (changelog_date_to_timestamp(s, cee, &timestamp) == -1) {
            if (s == NULL) {
                s = "";
            }

            warnx(_("*** unable to read the changelog date \"%s\""), s);
            free_changelog_arrays(times, names, texts);
            r = -1;
            goto cleanup;
        }

        /* Get name */
        if (json_object_object_get_ex(entry, "name", &obj)) {
            name = json_object_get_string(obj);
        }

        /* Get text array and join back to string with newlines */
        if (json_object_object_get_ex(entry, "text", &obj)) {
            changelog_text = join_changelog_text(obj);

            if (changelog_text == NULL) {
                warnx(_("*** changelog entry %zu has text that is not an array of strings"), i);
                free_changelog_arrays(times, names, texts);
                r = -1;
                goto cleanup;
            }
        }

        /* the date parsed above, so only the name and text can be missing */
        if (name != NULL && changelog_text != NULL) {
            json_object_array_add(times, json_object_new_int(timestamp));
            json_object_array_add(names, json_object_new_string(name));
            json_object_array_add(texts, json_object_new_string(changelog_text));
        } else {
            warnx(_("*** invalid changelog entry at index %zu"), i);
        }

        free(changelog_text);
    }

    /* rpm turns away a header carrying a tag with a count of zero */
    if (json_object_array_length(times) == 0) {
        free_changelog_arrays(times, names, texts);
        goto cleanup;
    }

    /* Create the CHANGELOGTIME tag entry */
    entry = json_object_new_object();
    json_object_object_add(entry, "tag", json_object_new_string(rpmTagGetName(RPMTAG_CHANGELOGTIME)));
    json_object_object_add(entry, "type", json_object_new_string(strtagtype(RPM_INT32_TYPE)));
    json_object_object_add(entry, "value", times);
    json_object_array_add(tags, entry);

    /* Create the CHANGELOGNAME tag entry */
    entry = json_object_new_object();
    json_object_object_add(entry, "tag", json_object_new_string(rpmTagGetName(RPMTAG_CHANGELOGNAME)));
    json_object_object_add(entry, "type", json_object_new_string(strtagtype(RPM_STRING_ARRAY_TYPE)));
    json_object_object_add(entry, "value", names);
    json_object_array_add(tags, entry);

    /* Create the CHANGELOGTEXT tag entry */
    entry = json_object_new_object();
    json_object_object_add(entry, "tag", json_object_new_string(rpmTagGetName(RPMTAG_CHANGELOGTEXT)));
    json_object_object_add(entry, "type", json_object_new_string(strtagtype(RPM_STRING_ARRAY_TYPE)));
    json_object_object_add(entry, "value", texts);
    json_object_array_add(tags, entry);

cleanup:
    if (cee != (locale_t) 0) {
        freelocale(cee);
    }

    return r;
}

/*
 * Check if a tag is a changelog tag that should be excluded from normal tag processing.
 */
bool
is_changelog_tag(rpmTagVal tag)
{
    if (tag == RPMTAG_CHANGELOGTIME || tag == RPMTAG_CHANGELOGNAME || tag == RPMTAG_CHANGELOGTEXT) {
        return true;
    }

    return false;
}
