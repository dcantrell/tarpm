/*
 * Copyright The rpminspect Project Authors
 * Copyright The tarpm Project Authors
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

/**
 * @file
 * @brief The librpm payload reader and a few header helpers.
 *
 * librpm reads the stripped cpio archive libarchive cannot, which is
 * every v6 format payload and a v4 format one with Longfilesizes.
 */

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <err.h>
#include <limits.h>
#include <archive.h>
#include <archive_entry.h>
#include <rpm/rpmlib.h>
#include <rpm/header.h>
#include <rpm/rpmts.h>

#include "tarpm.h"

/* Returns true if file index fx is in the hard link set of the current entry */
static bool
in_link_set(rpmfi fi, const int fx)
{
    uint32_t i = 0;
    uint32_t n = 0;
    const int *links = NULL;

    n = rpmfiFLinks(fi, &links);

    for (i = 0; i < n; i++) {
        if (links[i] == fx) {
            return true;
        }
    }

    return false;
}

/*
 * Count the entries the payload should hand us.  That is every file
 * in the header but a %ghost, which is in the header and not the
 * payload.
 */
static size_t
payload_entries(rpmfiles files)
{
    size_t n = 0;
    rpmfi fi = NULL;

    fi = rpmfilesIter(files, RPMFI_ITER_FWD);

    if (fi == NULL) {
        return 0;
    }

    while (rpmfiNext(fi) >= 0) {
        if (rpmfiFFlags(fi) & RPMFILE_GHOST) {
            continue;
        }

        n++;
    }

    rpmfiFree(fi);
    return n;
}

/*
 * Write the data of a regular file entry to disk.  We read all of it
 * even when a write fails so the iterator stays in step with the
 * payload.  Returns 0 on success, -1 when the write failed and -2
 * when the payload could not be read, which ends the unpack.
 */
static int
write_payload_file(rpmfi fi, struct archive *output, char *buf, const bool writing)
{
    int r = 0;
    bool ok = writing;
    rpm_loff_t left = 0;
    size_t len = 0;
    ssize_t got = 0;

    left = rpmfiFSize(fi);

    while (left) {
        if (left > BUFSIZ) {
            len = BUFSIZ;
        } else {
            len = left;
        }

        /* rpm 4.14 returns size_t here and later releases ssize_t */
        got = rpmfiArchiveRead(fi, buf, len);

        if (got != (ssize_t) len) {
            warnx(_("*** error reading file from RPM payload"));
            return -2;
        }

        if (ok && archive_write_data(output, buf, len) != (ssize_t) len) {
            warnx_escaped("archive_write_data: %s", archive_error_string(output));
            ok = false;
            r = -1;
        }

        left -= len;
    }

    return r;
}

/* What open_payload() gives back for reading the payload with librpm */
struct payload_reader {
    rpmts ts;
    Header hdr;
    FD_t fdi;
    FD_t gzdi;
    rpmfiles files;
    rpmfi fi;
};

/*
 * Open the package and set up a librpm iterator over its payload.  A
 * hard link set hands over its content with the first link, so a
 * hardlink names an earlier entry.  Returns 0 on success and -1 on
 * failure.  Either way close_payload() frees what was set up.
 */
static int
open_payload(const char *rpm, struct payload_reader *pr)
{
    rpmVSFlags vsflags = RPMVSF_MASK_NODIGESTS | RPMVSF_MASK_NOSIGNATURES | RPMVSF_NOHDRCHK;
    const char *compr = NULL;
    char *rpmio_flags = NULL;
    rpmRC rc = RPMRC_OK;

    memset(pr, '\0', sizeof(*pr));

    /* create librpm widgets */
    pr->ts = rpmtsCreate();
    rpmtsSetVSFlags(pr->ts, vsflags);

    /* open the package */
    pr->fdi = Fopen(rpm, "r.ufdio");

    if (pr->fdi == NULL || Ferror(pr->fdi)) {
        warnx(_("Fopen failed for %s: %s"), rpm, Fstrerror(pr->fdi));

        if (pr->fdi) {
            Fclose(pr->fdi);
        }

        pr->fdi = NULL;
        return -1;
    }

    rc = rpmReadPackageFile(pr->ts, pr->fdi, rpm, &pr->hdr);

    /* librpm says why, errno here is left over from something else */
    if (rc == RPMRC_NOTFOUND || rc == RPMRC_FAIL) {
        warnx(_("*** %s is not a valid RPM"), rpm);
        Fclose(pr->fdi);
        pr->fdi = NULL;
        return -1;
    }

    /* determine how to read the payload */
    compr = headerGetString(pr->hdr, RPMTAG_PAYLOADCOMPRESSOR);

    /* default to "gzip" for compr */
    if (compr == NULL) {
        compr = "gzip";
    }

    /* build the flags for librpm */
    xasprintf(&rpmio_flags, "r.%s", compr);

    /* open the payload */
    pr->gzdi = Fdopen(pr->fdi, rpmio_flags);
    free(rpmio_flags);

    if (pr->gzdi == NULL) {
        warnx("*** Fdopen: %s", Fstrerror(pr->fdi));
        return -1;
    }

    pr->files = rpmfilesNew(NULL, pr->hdr, 0, RPMFI_KEEPHEADER);

    if (pr->files == NULL) {
        warnx("*** rpmfilesNew returned NULL");
        return -1;
    }

    /* a hardlink names an earlier entry, so the content comes first */
    pr->fi = rpmfiNewArchiveReader(pr->gzdi, pr->files, RPMFI_ITER_READ_ARCHIVE_CONTENT_FIRST);

    if (pr->fi == NULL) {
        warnx("*** rpmfiNewArchiveReader returned NULL");
        return -1;
    }

    return 0;
}

/* Free what open_payload() set up */
static void
close_payload(struct payload_reader *pr)
{
    if (pr->gzdi) {
        Fclose(pr->gzdi);
    } else if (pr->fdi) {
        Fclose(pr->fdi);
    }

    rpmfilesFree(pr->files);
    rpmfiFree(pr->fi);
    headerFree(pr->hdr);
    rpmtsFree(pr->ts);
    memset(pr, '\0', sizeof(*pr));
    return;
}

/*
 * Unpack the payload of an RPM in to dest with librpm.  This is the
 * reader for the stripped cpio archive libarchive cannot read, which
 * is every v6 format payload and a v4 format one with Longfilesizes.
 * The entries go straight to the same libarchive disk writer
 * unpack_archive() uses, so nothing is written anywhere else.  An
 * entry that fails is skipped like unpack_archive() does.  Returns 0
 * if every entry went in and -1 otherwise.
 *
 * A lot of this is adapted from rpm2archive.c from the rpm sources.
 */
int
unpack_rpm_payload(const char *rpm, const char *dest, const bool verbose)
{
    struct payload_reader pr;
    rpmfiles files = NULL;
    rpmfi fi = NULL;
    struct archive *output = NULL;
    struct archive_entry *entry = NULL;
    char cwd[PATH_MAX + 1];
    char *buf = NULL;
    size_t seen = 0;
    size_t expected = 0;
    size_t missing = 0;
    rpm_mode_t mode = 0;
    int nlink = 0;
    int rc = 0;
    int r = 0;
    int ret = -1;
    bool writing = false;
    bool changed_dir = false;
    const char *dn = NULL;
    char *filename = NULL;
    char *hardlink = NULL;
    int hardlinkfx = -1;
    char *errstr = NULL;

    if (rpm == NULL || dest == NULL) {
        return -1;
    }

    memset(cwd, '\0', sizeof(cwd));
    memset(&pr, '\0', sizeof(pr));

    if (open_payload(rpm, &pr) != 0) {
        goto cleanup;
    }

    files = pr.files;
    fi = pr.fi;
    expected = payload_entries(files);

    /* the entry paths are relative, so we work from dest */
    if (getcwd(cwd, PATH_MAX) == NULL) {
        warn("getcwd");
        goto cleanup;
    }

    if (chdir(dest) != 0) {
        warn("chdir");
        goto cleanup;
    }

    changed_dir = true;
    ret = 0;
    output = new_disk_writer();
    entry = archive_entry_new();
    buf = xalloc(BUFSIZ);

    /* iterate over every entry in the payload */
    while (true) {
        rc = rpmfiNext(fi);

        if (rc == RPMERR_ITER_END) {
            /*
             * A hard link set the payload carries out of order stops
             * the content first iterator here rather than at a
             * missing file, so a short count is all we get to tell us
             * the rest of the payload never arrived.
             */
            if (seen < expected) {
                missing = expected - seen;
                warnx(_("*** the RPM payload ended early with %zu %s missing"), missing, N_("entry", "entries", missing));
                ret = -1;
            }

            break;
        }

        /* a bad or truncated payload is an error, not the end */
        if (rc < 0) {
            errstr = rpmfileStrerror(rc);
            warnx(_("*** error reading RPM payload: %s"), errstr);
            free(errstr);
            ret = -1;
            break;
        }

        seen++;
        mode = rpmfiFMode(fi);
        nlink = rpmfiFNlink(fi);

        archive_entry_clear(entry);
        dn = rpmfiDN(fi);

        if (dn == NULL || !strcmp(dn, "")) {
            dn = "/";
        }

        xasprintf(&filename, ".%s%s", dn, rpmfiBN(fi));
        archive_entry_copy_pathname(entry, filename);
        free(filename);

        archive_entry_set_size(entry, rpmfiFSize(fi));
        archive_entry_set_filetype(entry, mode & S_IFMT);
        archive_entry_set_perm(entry, mode);
        archive_entry_set_uname(entry, rpmfiFUser(fi));
        archive_entry_set_gname(entry, rpmfiFGroup(fi));
        archive_entry_set_rdev(entry, rpmfiFRdev(fi));
        archive_entry_set_mtime(entry, rpmfiFMtime(fi), 0);

        if (S_ISLNK(mode)) {
            archive_entry_set_symlink(entry, rpmfiFLink(fi));
        }

        archive_entry_set_nlink(entry, nlink);

        /* the first link carries the content and the rest name it */
        if (nlink > 1) {
            if (rpmfiArchiveHasContent(fi)) {
                free(hardlink);
                hardlink = xstrdup(archive_entry_pathname(entry));
                hardlinkfx = rpmfiFX(fi);
            } else if (hardlink != NULL && in_link_set(fi, hardlinkfx)) {
                archive_entry_set_hardlink(entry, hardlink);
                archive_entry_set_size(entry, 0);
            } else {
                /* an empty file of the recorded size would be wrong */
                warnx_escaped(_("*** %s is a hard link with no earlier link to point at, skipping it"), archive_entry_pathname(entry));
                ret = -1;
                continue;
            }
        }

        if (verbose) {
            print_entry_path(entry);
        }

        restrict_mode(entry);
        writing = true;

        if (archive_write_header(output, entry) != ARCHIVE_OK) {
            warnx_escaped("archive_write_header: %s", archive_error_string(output));
            writing = false;
            ret = -1;
        }

        if (S_ISREG(mode) && (nlink == 1 || rpmfiArchiveHasContent(fi))) {
            r = write_payload_file(fi, output, buf, writing);

            if (r == -2) {
                ret = -1;
                break;
            }

            if (r != 0) {
                ret = -1;
            }
        }

        r = archive_write_finish_entry(output);

        if (r < ARCHIVE_WARN) {
            ret = -1;
        } else if (r != ARCHIVE_OK) {
            warnx_escaped("archive_write_finish_entry: %s", archive_error_string(output));
        }
    }

    /* closing sets the directory modes and times libarchive held back */
    r = archive_write_close(output);

    if (r != ARCHIVE_OK) {
        warnx_escaped("archive_write_close: %s", archive_error_string(output));

        if (r < ARCHIVE_WARN) {
            ret = -1;
        }
    }

cleanup:
    free(buf);
    free(hardlink);

    if (entry) {
        archive_entry_free(entry);
    }

    if (output) {
        archive_write_free(output);
    }

    close_payload(&pr);

    /* change back to original directory */
    if (changed_dir && chdir(cwd) != 0) {
        warn("chdir");
        ret = -1;
    }

    return ret;
}

/*
 * Write all len bytes of buf to fd.  Returns 0 on success and -1 with
 * errno set on failure.
 */
static int
write_all(const int fd, const char *buf, size_t len)
{
    ssize_t n = 0;

    while (len > 0) {
        n = write(fd, buf, len);

        if (n == -1) {
            if (errno == EINTR) {
                continue;
            }

            return -1;
        }

        buf += n;
        len -= (size_t) n;
    }

    return 0;
}

/*
 * Copy the data of the current payload entry to fd.  Returns 0 on
 * success, -1 with errno set when the write failed and -2 when the
 * payload could not be read.  Either failure ends the run, so we do
 * not bother reading the rest of the entry.
 */
static int
copy_payload_data(rpmfi fi, const int fd, char *buf)
{
    rpm_loff_t left = 0;
    size_t len = 0;
    ssize_t got = 0;

    left = rpmfiFSize(fi);

    while (left) {
        if (left > BUFSIZ) {
            len = BUFSIZ;
        } else {
            len = left;
        }

        /* rpm 4.14 returns size_t here and later releases ssize_t */
        got = rpmfiArchiveRead(fi, buf, len);

        if (got != (ssize_t) len) {
            warnx(_("*** error reading file from RPM payload"));
            return -2;
        }

        if (write_all(fd, buf, len) == -1) {
            return -1;
        }

        left -= len;
    }

    return 0;
}

/*
 * Copy what copy_payload_data() put in the file from to fd.  Returns
 * 0 on success and -1 on failure after warning why.
 */
static int
copy_back(const int from, const int fd, char *buf)
{
    ssize_t n = 0;

    if (lseek(from, 0, SEEK_SET) == -1) {
        warn("lseek");
        return -1;
    }

    while ((n = read(from, buf, BUFSIZ)) != 0) {
        if (n == -1) {
            if (errno == EINTR) {
                continue;
            }

            warn("read");
            return -1;
        }

        if (write_all(fd, buf, (size_t) n) == -1) {
            warn("write");
            return -1;
        }
    }

    return 0;
}

/*
 * Pick the files in the header the members name.  A member names a
 * file when the two match once skip_root() is done with them.  Only a
 * regular file in the payload has data to write, so anything else is
 * an error.  selected gets set for the files we write.  Returns the
 * number of files selected, and sets *ret to -1 for a member that
 * names nothing we can write.
 */
static int
select_members(rpmfiles files, char * const *members, const size_t nmembers, bool *selected, int *ret)
{
    int fx = 0;
    int nfiles = 0;
    int nselected = 0;
    size_t m = 0;
    bool *found = NULL;
    bool want = false;
    char *fn = NULL;
    rpm_mode_t mode = 0;

    found = xcalloc(nmembers, sizeof(*found));
    nfiles = rpmfilesFC(files);

    for (fx = 0; fx < nfiles; fx++) {
        fn = rpmfilesFN(files, fx);

        if (fn == NULL) {
            continue;
        }

        want = false;

        for (m = 0; m < nmembers; m++) {
            if (members[m] == NULL || *members[m] == '\0') {
                continue;
            }

            if (!strcmp(skip_root(fn), skip_root(members[m]))) {
                found[m] = true;
                want = true;
            }
        }

        if (!want) {
            free(fn);
            continue;
        }

        mode = rpmfilesFMode(files, fx);

        if (rpmfilesFFlags(files, fx) & RPMFILE_GHOST) {
            warnx_escaped(_("*** %s is a %%ghost file and not in the payload"), fn);
            *ret = -1;
        } else if (S_ISDIR(mode)) {
            warnx_escaped(_("*** %s is a directory"), fn);
            *ret = -1;
        } else if (!S_ISREG(mode)) {
            warnx_escaped(_("*** %s is not a regular file"), fn);
            *ret = -1;
        } else {
            selected[fx] = true;
            nselected++;
        }

        free(fn);
    }

    for (m = 0; m < nmembers; m++) {
        if (!found[m]) {
            warnx_escaped(_("*** %s is not in the package"), str_or_empty(members[m]));
            *ret = -1;
        }
    }

    free(found);
    return nselected;
}

/* Print the name of a file we write with -v */
static void
verbose_member(rpmfiles files, const int fx)
{
    char *fn = NULL;

    if (!verbose) {
        return;
    }

    fn = rpmfilesFN(files, fx);
    verbose_detail("./%s", skip_root(fn));
    free(fn);
    return;
}

/*
 * Write the data of the payload files the members name to standard
 * output.  The files come out in the order the payload holds them,
 * the way tar(1) does it.  librpm reads every payload, so we do not
 * bother with libarchive here.  A hard link set carries its data once,
 * so when more than one of its names was asked for we keep the data
 * in a temporary file and write it out once for each.  Returns 0 if
 * every member was written and -1 otherwise.
 */
int
unpack_to_stdout(const char *rpm, char * const *members, const size_t nmembers)
{
    struct payload_reader pr;
    bool *selected = NULL;
    bool *done = NULL;
    int *targets = NULL;
    int ntargets = 0;
    int nselected = 0;
    int ndone = 0;
    int nfiles = 0;
    int fx = 0;
    int i = 0;
    int r = 0;
    int rc = 0;
    int ret = 0;
    int out = STDOUT_FILENO;
    uint32_t j = 0;
    uint32_t nlinks = 0;
    const int *links = NULL;
    bool fatal = false;
    char *buf = NULL;
    char *fn = NULL;
    char *errstr = NULL;
    FILE *tmp = NULL;

    if (rpm == NULL || members == NULL || nmembers == 0) {
        return -1;
    }

    memset(&pr, '\0', sizeof(pr));

    if (open_payload(rpm, &pr) != 0) {
        ret = -1;
        goto cleanup;
    }

    /* one more so a package with no files still gets a buffer */
    nfiles = rpmfilesFC(pr.files);

    if (nfiles < 0) {
        nfiles = 0;
    }

    selected = xcalloc((size_t) nfiles + 1, sizeof(*selected));
    done = xcalloc((size_t) nfiles + 1, sizeof(*done));
    targets = xcalloc((size_t) nfiles + 1, sizeof(*targets));

    nselected = select_members(pr.files, members, nmembers, selected, &ret);

    /* nothing to write means no reason to read the payload */
    if (nselected == 0) {
        goto cleanup;
    }

    verbose_stage(_("Writing to standard output from %s"), rpm);
    buf = xalloc(BUFSIZ);

    while (ndone < nselected) {
        rc = rpmfiNext(pr.fi);

        if (rc == RPMERR_ITER_END) {
            break;
        }

        /* a bad or truncated payload is an error, not the end */
        if (rc < 0) {
            errstr = rpmfileStrerror(rc);
            warnx(_("*** error reading RPM payload: %s"), errstr);
            free(errstr);
            fatal = true;
            break;
        }

        if (!S_ISREG(rpmfiFMode(pr.fi))) {
            continue;
        }

        /* the first link carries the content and the rest name it */
        ntargets = 0;

        if (rpmfiFNlink(pr.fi) > 1) {
            if (!rpmfiArchiveHasContent(pr.fi)) {
                continue;
            }

            nlinks = rpmfiFLinks(pr.fi, &links);

            for (j = 0; links != NULL && j < nlinks; j++) {
                fx = links[j];

                if (fx >= 0 && fx < nfiles && selected[fx] && !done[fx]) {
                    done[fx] = true;
                    targets[ntargets++] = fx;
                }
            }
        } else {
            fx = rpmfiFX(pr.fi);

            if (fx >= 0 && fx < nfiles && selected[fx] && !done[fx]) {
                done[fx] = true;
                targets[ntargets++] = fx;
            }
        }

        if (ntargets == 0) {
            continue;
        }

        /* an empty file has no data to copy or buffer */
        if (rpmfiFSize(pr.fi) == 0) {
            for (i = 0; i < ntargets; i++) {
                verbose_member(pr.files, targets[i]);
            }

            ndone += ntargets;
            continue;
        }

        /* two names for the same data need the data twice */
        if (ntargets == 1) {
            out = STDOUT_FILENO;
            verbose_member(pr.files, targets[0]);
        } else {
            tmp = tmpfile();

            if (tmp == NULL) {
                warn("tmpfile");
                fatal = true;
                break;
            }

            out = fileno(tmp);
        }

        r = copy_payload_data(pr.fi, out, buf);

        if (r == -1) {
            warn("write");
        }

        if (r != 0) {
            fatal = true;
            break;
        }

        for (i = 0; i < ntargets; i++) {
            if (tmp != NULL) {
                verbose_member(pr.files, targets[i]);

                if (copy_back(fileno(tmp), STDOUT_FILENO, buf) == -1) {
                    fatal = true;
                    break;
                }
            }

            ndone++;
        }

        if (tmp != NULL) {
            fclose(tmp);
            tmp = NULL;
        }

        if (fatal) {
            break;
        }
    }

    if (fatal) {
        ret = -1;
        goto cleanup;
    }

    /* a selected file the payload never handed us */
    for (fx = 0; fx < nfiles; fx++) {
        if (selected[fx] && !done[fx]) {
            fn = rpmfilesFN(pr.files, fx);
            warnx_escaped(_("*** %s is missing from the RPM payload"), fn);
            free(fn);
            ret = -1;
        }
    }

cleanup:
    if (tmp != NULL) {
        fclose(tmp);
    }

    free(buf);
    free(selected);
    free(done);
    free(targets);
    close_payload(&pr);

    return ret;
}

/*
 * Return an RPM header struct for the given package filename.
 */
Header
get_header(const char *pkg)
{
    Header h;
    rpmts ts;
    FD_t fd;
    rpmRC result;

    if (pkg == NULL) {
        return NULL;
    }

    fd = Fopen(pkg, "r.ufdio");

    if (fd == NULL || Ferror(fd)) {
        warnx(_("Fopen failed for %s: %s"), pkg, Fstrerror(fd));

        if (fd) {
            Fclose(fd);
        }

        return NULL;
    }

    ts = rpmtsCreate();
    rpmtsSetVSFlags(ts, _RPMVSF_NODIGESTS | _RPMVSF_NOSIGNATURES);
    result = rpmReadPackageFile(ts, fd, pkg, &h);
    rpmtsFree(ts);
    Fclose(fd);

    if (result != RPMRC_OK) {
        return NULL;
    }

    return h;
}

/*
 * Get and return the named RPM header tag as a string.
 */
char *
get_rpmtag_str(Header h, rpmTagVal tag)
{
    char *val = NULL;
    const char *str = NULL;
    rpmtd td = NULL;
    rpm_count_t td_size;

    /* no header means no tag value */
    if (h == NULL) {
        return NULL;
    }

    td = rpmtdNew();

    if (td == NULL) {
        return NULL;
    }

    /* NOTE: this function returns 1 for success, not RPMRC_OK */
    if (headerGet(h, tag, td, HEADERGET_MINMEM | HEADERGET_EXT) != 1) {
        goto val_cleanup;
    }

    td_size = rpmtdCount(td);

    if (td_size != 1) {
        goto val_cleanup;
    }

    /* a tag that is not a string has no string value */
    str = rpmtdGetString(td);

    if (str != NULL) {
        val = xstrdup(str);
    }

val_cleanup:
    rpmtdFree(td);
    return val;
}

/*
 * Returns the RPMTAG_ARCH or "src" if it's a source RPM.
 * NOTE: Do not free() what this function returns.
 */
const char *
get_header_arch(Header h)
{
    if (h == NULL) {
        return NULL;
    }

    if (headerIsSource(h)) {
        return SRPM_ARCH_NAME;
    } else {
        return headerGetString(h, RPMTAG_ARCH);
    }
}

/*
 * Get the RPMTAG_NEVR extension tag.
 * NOTE: Caller must free this result.
 */
char *
get_nevr(Header h)
{
    return get_rpmtag_str(h, RPMTAG_NEVR);
}

/*
 * Get the RPMTAG_NEVRA extension tag equivalent.  Do not use
 * RPMTAG_NEVRA directly here because on source RPMs, the "A" part of
 * NEVRA will have been written at rpmbuild time and does not report
 * "source" as the architecture but rather the architecture that you
 * ran rpmbuild on.
 * NOTE: Caller must free this result.
 */
char *
get_nevra(Header h)
{
    char *r = NULL;
    const char *a = NULL;

    if (h == NULL) {
        return NULL;
    }

    r = get_nevr(h);

    if (r == NULL) {
        return NULL;
    }

    a = get_header_arch(h);

    if (a) {
        return strappend(r, ".", a, NULL);
    }

    return r;
}
