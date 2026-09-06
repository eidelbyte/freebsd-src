/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Eidel Solomon <mail@eidelbyte.net>
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHORS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHORS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

/*
 * A GEOM_LABEL layer for the loader, built the way the geli layer in
 * gelidev.c is built.
 *
 * glabel(8) keeps its record in the last sector of a provider, and the
 * kernel publishes that provider one sector shorter as label/NAME.
 * Whatever is stacked on the label is sized by the shorter provider: a
 * geli's record then sits in the second to last sector of the disk, and
 * a zfs vdev's end labels are placed relative to the shorter size.  The
 * loader tastes geli at the physical last sector and sizes vdevs by the
 * whole partition, so a label hides both from it.
 *
 * label_probe_and_attach() is called from devopen() after a DEVT_DISK
 * device opens, before the geli probe.	 It reads the last sector, and if
 * that holds a glabel record written for a provider of exactly this
 * size, it puts a label_devdesc into the open_file in place of the
 * host's disk_devdesc.	 The label_devdesc passes I/O through to the host
 * unchanged (a label starts at offset 0 of its provider), answers
 * DIOCGMEDIASIZE one sector short, and formats its name as label/NAME:.
 * The geli probe that runs next therefore looks in the right sector and
 * names the label in its passphrase prompt, and zfs sizes the vdev as the
 * kernel did.
 */

#include <stand.h>
#include <sys/disk.h>
#include <sys/queue.h>
#include <geom/label/g_label.h>
#include "disk.h"
#include "geliboot.h"

static int  label_dev_init(void);
static int  label_dev_strategy(void *, int, daddr_t, size_t, char *,
    size_t *);
static int  label_dev_open(struct open_file *f, ...);
static int  label_dev_close(struct open_file *f);
static int  label_dev_ioctl(struct open_file *, u_long, void *);
static int  label_dev_print(int);
static void label_dev_cleanup(void);
static char *label_dev_fmtdev(struct devdesc *);

/*
 * label_devsw never appears in any arch's global devsw array.	It is only
 * reached through a label_devdesc that label_probe_and_attach() has put
 * into an open_file.
 */
static struct devsw label_devsw = {
	.dv_name     = "disk",
	.dv_type     = DEVT_DISK,
	.dv_init     = label_dev_init,
	.dv_strategy = label_dev_strategy,
	.dv_open     = label_dev_open,
	.dv_close    = label_dev_close,
	.dv_ioctl    = label_dev_ioctl,
	.dv_print    = label_dev_print,
	.dv_cleanup  = label_dev_cleanup,
	.dv_fmtdev   = label_dev_fmtdev,
	.dv_parsedev = disk_parsedev,
};

/*
 * "label/", a 16-byte name with every byte escaped as %XX at worst, ":"
 * and the NUL.
 */
#define LABEL_NAMELEN	64

/*
 * One entry per host provider looked at, so its last sector is read once.
 * The key is the host's formatted name together with its devsw: a raw
 * partition and a geli attached on it format to the same name.
 */
struct known_label {
	char			hostname[DEV_DEVLEN];
	struct devsw		*hostdev;
	bool			islabel;
	uint64_t		mediasize;		/* one sector short */
	u_int			sectorsize;		/* the host's */
	char			name[LABEL_NAMELEN];	/* "label/NAME:" */
	SLIST_ENTRY(known_label)	entries;
};

static SLIST_HEAD(known_label_head, known_label) known_labels_head =
    SLIST_HEAD_INITIALIZER(known_labels_head);

/*
 * A label_devdesc replaces the host's disk_devdesc in an open_file while
 * the label is attached.  The host's desc is kept so that I/O can be
 * passed to it and so that close can put it back.
 */
struct label_devdesc {
	struct disk_devdesc	ddd;		/* Must be first. */
	struct disk_devdesc	*hdesc;		/* provider with the label */
	struct known_label	*klabel;
};

static int
label_dev_init(void)
{

	/*
	 * Since label_devsw never gets referenced in any arch's global devsw
	 * table, this function should never get called.
	 */
	panic("%s: should never be called", __func__);
	return (ENXIO);
}

/*
 * A label covers its provider from offset 0 up to the record sector, so a
 * block number means the same thing on both sides: pass I/O through.
 */
static int
label_dev_strategy(void *devdata, int rw, daddr_t blk, size_t size,
    char *buf, size_t *rsize)
{
	struct label_devdesc *ldesc;

	ldesc = (struct label_devdesc *)devdata;
	return (ldesc->hdesc->dd.d_dev->dv_strategy(ldesc->hdesc, rw, blk,
	    size, buf, rsize));
}

static int
label_dev_open(struct open_file *f, ...)
{

	/*
	 * Since label_devsw never gets referenced in any arch's global devsw
	 * table, this function should never get called.
	 */
	panic("%s: should never be called", __func__);
	return (ENXIO);
}

static int
label_dev_close(struct open_file *f)
{
	struct label_devdesc *ldesc;

	/*
	 * Detach the label_devdesc from the open_file and reattach the
	 * host provider's disk_devdesc; this undoes the work done at the
	 * end of label_probe_and_attach().  Call the host provider's
	 * dv_close() (because that's what our caller thought it was doing).
	 */
	ldesc = (struct label_devdesc *)f->f_devdata;
	f->f_devdata = ldesc->hdesc;
	f->f_dev = ldesc->hdesc->dd.d_dev;
	free(ldesc);
	f->f_dev->dv_close(f);
	return (0);
}

static int
label_dev_ioctl(struct open_file *f, u_long cmd, void *data)
{
	struct label_devdesc *ldesc;

	ldesc = (struct label_devdesc *)f->f_devdata;
	switch (cmd) {
	case DIOCGSECTORSIZE:
		*(u_int *)data = ldesc->klabel->sectorsize;
		break;
	case DIOCGMEDIASIZE:
		*(uint64_t *)data = ldesc->klabel->mediasize;
		break;
	default:
		return (ENOTTY);
	}
	return (0);
}

static int
label_dev_print(int verbose)
{

	/*
	 * Since label_devsw never gets referenced in any arch's global devsw
	 * table, this function should never get called.
	 */
	panic("%s: should never be called", __func__);
	return (ENXIO);
}

static void
label_dev_cleanup(void)
{

	/*
	 * Since label_devsw never gets referenced in any arch's global devsw
	 * table, this function should never get called.
	 */
	panic("%s: should never be called", __func__);
}

/*
 * The name the kernel gives the provider, so that prompts about it read
 * the way the kernel's messages will.
 */
static char *
label_dev_fmtdev(struct devdesc *vdev)
{
	struct label_devdesc *ldesc;

	ldesc = (struct label_devdesc *)vdev;
	return (ldesc->klabel->name);
}

static bool
label_isspace(unsigned char c)
{

	return (c == ' ' || (c >= '\t' && c <= '\r'));
}

/*
 * Build "label/NAME:" from the record's name field the way the kernel
 * builds the provider's name (g_label_mangle_name() and
 * g_label_is_name_ok() in sys/geom/label/g_label.c): blanks trimmed at
 * both ends, anything not plainly printable escaped as %XX, and the ../
 * forms refused.  Returns false for a name the kernel would refuse too.
 */
static bool
label_name(const char *field, size_t fieldlen, char *out, size_t outlen)
{
	char raw[sizeof(((struct g_label_metadata *)0)->md_label) + 1];
	char name[LABEL_NAMELEN];
	const char *s;
	size_t len, n;
	unsigned char c;

	if (fieldlen >= sizeof(raw))
		return (false);
	memcpy(raw, field, fieldlen);
	raw[fieldlen] = '\0';
	len = strlen(raw);
	while (len > 0 && label_isspace(raw[len - 1]))
		raw[--len] = '\0';

	n = 0;
	for (s = raw; *s != '\0'; s++) {
		c = (unsigned char)*s;
		if (n == 0 && label_isspace(c))
			continue;
		if (c < ' ' || c > '~' || label_isspace(c) || c == '"' ||
		    c == '%') {
			if (n + 3 >= sizeof(name))
				return (false);
			snprintf(name + n, sizeof(name) - n, "%%%02X", c);
			n += 3;
		} else {
			if (n + 1 >= sizeof(name))
				return (false);
			name[n++] = c;
		}
	}
	name[n] = '\0';
	if (n == 0)
		return (false);
	if (strncmp(name, "../", 3) == 0 || strstr(name, "/../") != NULL)
		return (false);
	if ((s = strstr(name, "/..")) != NULL && s[3] == '\0')
		return (false);
	if (snprintf(out, outlen, "label/%s:", name) >= (int)outlen)
		return (false);
	return (true);
}

/*
 * Read the host's last sector and decide whether it holds a glabel record
 * for this very provider, under the kernel's rule (g_label_generic_taste()
 * in sys/geom/label/g_label.c): the magic, a version we know, and for a
 * version 2 record a provider size that matches exactly.  The answer is
 * recorded either way.	 Returns NULL only when the sector could not be
 * read, so that a later open tries again.
 */
static struct known_label *
label_taste(struct open_file *f, struct disk_devdesc *hdesc,
    const char *hostname)
{
	struct g_label_metadata md;
	struct known_label *kl;
	uint64_t mediasize;
	u_int sectorsize;
	char *buf;
	int rc;

	if (hdesc->dd.d_dev->dv_ioctl(f, DIOCGMEDIASIZE, &mediasize) != 0)
		return (NULL);
	if (hdesc->dd.d_dev->dv_ioctl(f, DIOCGSECTORSIZE, &sectorsize) != 0)
		return (NULL);
	if (sectorsize < sizeof(md) || mediasize < sectorsize ||
	    (mediasize % sectorsize) != 0)
		return (NULL);
	if ((buf = malloc(sectorsize)) == NULL)
		return (NULL);
	rc = hdesc->dd.d_dev->dv_strategy(hdesc, F_READ,
	    (mediasize - sectorsize) / DEV_BSIZE, sectorsize, buf, NULL);
	if (rc != 0) {
		free(buf);
		return (NULL);
	}

	if ((kl = malloc(sizeof(*kl))) == NULL) {
		free(buf);
		return (NULL);
	}
	memset(kl, 0, sizeof(*kl));
	strlcpy(kl->hostname, hostname, sizeof(kl->hostname));
	kl->hostdev = hdesc->dd.d_dev;
	SLIST_INSERT_HEAD(&known_labels_head, kl, entries);

	label_metadata_decode((const u_char *)buf, &md);
	free(buf);
	if (strncmp(md.md_magic, G_LABEL_MAGIC, sizeof(md.md_magic)) != 0)
		return (kl);
	if (md.md_version > G_LABEL_VERSION)
		return (kl);
	if (md.md_version >= 2 && md.md_provsize != mediasize)
		return (kl);
	if (!label_name(md.md_label, sizeof(md.md_label), kl->name,
	    sizeof(kl->name)))
		return (kl);
	kl->islabel = true;
	kl->mediasize = mediasize - sectorsize;
	kl->sectorsize = sectorsize;
	return (kl);
}

/*
 * label_probe_and_attach() is called from devopen() after it successfully
 * calls the dv_open() method of a DEVT_DISK device, and before the geli
 * probe.  If the provider described by the disk_devdesc ends in a glabel
 * record for itself, we create a label_devdesc and store it into the
 * open_file struct in place of the provider's disk_devdesc, so that
 * everything above sees the provider the way the kernel publishes it:
 * one sector shorter and named label/NAME.
 */
void
label_probe_and_attach(struct open_file *f)
{
	struct label_devdesc *ldesc;
	struct disk_devdesc *hdesc;
	struct known_label *kl;
	const char *hostname;

	hdesc = (struct disk_devdesc *)(f->f_devdata);

	/* We only work on DEVT_DISKs */
	if (hdesc->dd.d_dev->dv_type != DEVT_DISK)
		return;

	hostname = devformat(&hdesc->dd);
	SLIST_FOREACH(kl, &known_labels_head, entries) {
		if (kl->hostdev == hdesc->dd.d_dev &&
		    strcmp(kl->hostname, hostname) == 0)
			break;
	}
	if (kl == NULL) {
		kl = label_taste(f, hdesc, hostname);
		if (kl == NULL)
			return;
	}
	if (!kl->islabel)
		return;

	if ((ldesc = malloc(sizeof(*ldesc))) == NULL)
		return;
	ldesc->ddd.dd.d_dev = &label_devsw;
	ldesc->ddd.dd.d_opendata = NULL;
	ldesc->ddd.dd.d_unit = hdesc->dd.d_unit;
	ldesc->ddd.d_offset = hdesc->d_offset;
	ldesc->ddd.d_partition = hdesc->d_partition;
	ldesc->ddd.d_slice = hdesc->d_slice;
	ldesc->hdesc = hdesc;
	ldesc->klabel = kl;
	f->f_dev = ldesc->ddd.dd.d_dev;
	f->f_devdata = ldesc;
}
