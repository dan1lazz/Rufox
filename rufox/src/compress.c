/*
 * rufox — compressed disk images (Rufus: bled/)
 *
 * Rufus links libzip, liblzma, libbz2 and libzstd and decompresses while it
 * writes the device. On Linux the same decoders exist as small command-line
 * tools that ship with every distribution, so the port streams their stdout
 * straight into the target and never stages a decompressed copy on disk: a
 * 6 GiB .xz would otherwise need 6 GiB of free space on the system volume.
 *
 * The streaming writer lives in diskio.c (it shares the retrying writer with
 * the plain DD path); this file only knows how to ask the right tool for its
 * output, which is where the format-specific quirks are.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "rufox.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ----------------------------------------------------------------------- */
/* Tool selection                                                          */
/* ----------------------------------------------------------------------- */
typedef struct {
	const char *tool;
	const char *args[6];
} RfxCompressionTool;

static bool compression_tool(int compression, RfxCompressionTool *out)
{
	memset(out, 0, sizeof(*out));
	switch (compression) {
	case RFX_BLED_GZIP:
		out->tool = "gzip";
		out->args[0] = "-dc";
		return true;
	case RFX_BLED_BZIP2:
		out->tool = "bzip2";
		out->args[0] = "-dc";
		return true;
	case RFX_BLED_XZ:
		out->tool = "xz";
		out->args[0] = "-dc";
		out->args[1] = "--format=xz";
		return true;
	case RFX_BLED_LZMA:
		out->tool = "xz";
		out->args[0] = "-dc";
		out->args[1] = "--format=lzma";
		return true;
	case RFX_BLED_ZSTD:
		out->tool = "zstd";
		out->args[0] = "-dc";
		out->args[1] = "-q";
		return true;
	case RFX_BLED_ZIP:
		out->tool = "unzip";
		out->args[0] = "-p";
		return true;
	case RFX_BLED_VHD:
	default:
		return false;
	}
}

const char* rfx_compression_tool_name(int compression)
{
	RfxCompressionTool t;
	return compression_tool(compression, &t) ? t.tool : NULL;
}

bool rfx_decompress_tool_available(int compression)
{
	RfxCompressionTool t;
	if (!compression_tool(compression, &t))
		return false;
	g_autofree char *path = g_find_program_in_path(t.tool);
	return path != NULL;
}

/* The .tar/.tgz style suffix check in iso_scan.c may report ZIP; that sniff
 * happens on magic bytes instead (`PK\003\004`), so `unzip` has its own path
 * because the member name has to be passed explicitly. */
static bool zip_single_member(const char *path, char **member_out)
{
	char *argv[] = { (char*)"unzip", (char*)"-Z1", (char*)path, NULL };
	RfxProcResult res = { 0 };
	if (!rfx_run(argv, NULL, &res, NULL) || res.std_out == NULL) {
		rfx_proc_result_clear(&res);
		return false;
	}
	g_auto(GStrv) lines = g_strsplit(res.std_out, "\n", -1);
	int count = 0;
	char *first = NULL;
	for (int i = 0; lines[i] != NULL; i++) {
		if (*lines[i] == '\0') continue;
		if (first == NULL) first = lines[i];
		count++;
	}
	bool ok = count == 1 && first != NULL && !g_str_has_suffix(first, "/");
	if (ok && member_out != NULL)
		*member_out = g_strdup(first);
	rfx_proc_result_clear(&res);
	return ok;
}

static GPtrArray* build_argv(const char *path, int compression)
{
	g_autoptr(GPtrArray) argv = g_ptr_array_new_with_free_func(g_free);
	if (compression == RFX_BLED_ZIP) {
		/* `unzip -p` concatenates every member; a disk image zip holds
		 * exactly one file, so more than one is refused as ambiguous. */
		if (!zip_single_member(path, NULL))
			return NULL;
		g_ptr_array_add(argv, g_strdup("unzip"));
		g_ptr_array_add(argv, g_strdup("-p"));
		g_ptr_array_add(argv, g_strdup(path));
		g_ptr_array_add(argv, NULL);
		return g_steal_pointer(&argv);
	}
	RfxCompressionTool t;
	if (!compression_tool(compression, &t))
		return NULL;
	g_ptr_array_add(argv, g_strdup(t.tool));
	for (int i = 0; i < (int)G_N_ELEMENTS(t.args) && t.args[i] != NULL; i++)
		g_ptr_array_add(argv, g_strdup(t.args[i]));
	g_ptr_array_add(argv, g_strdup(path));
	g_ptr_array_add(argv, NULL);
	return g_steal_pointer(&argv);
}

/* ----------------------------------------------------------------------- */
/* Uncompressed size                                                       */
/* ----------------------------------------------------------------------- */
/* All three formats record the decompressed length in a header or footer, so
 * the capacity check works before a single byte is written. bzip2 does not:
 * its stream has to be decoded to the end (the size is stored in a block
 * header only if the encoder chose BTREE), so 0 means "unknown". */
uint64_t rfx_decompress_size(const char *path, int compression)
{
	g_return_val_if_fail(path != NULL, 0);
	RfxProcResult res = { 0 };
	bool ok = false;

	switch (compression) {
	case RFX_BLED_GZIP: {
		char *argv[] = { (char*)"gzip", (char*)"-l", (char*)path, NULL };
		ok = rfx_run(argv, NULL, &res, NULL);
		if (ok && res.std_out != NULL) {
			/* Row: <compressed> <uncompressed> <ratio>%% <name>.
			 * The uncompressed column is the *second* number, not the
			 * largest: an incompressible image makes the compressed size
			 * slightly bigger. */
			g_auto(GStrv) lines = g_strsplit(res.std_out, "\n", -1);
			for (int i = 0; lines[i] != NULL; i++) {
				if (g_str_has_prefix(lines[i], "compressed") ||
				    g_str_has_prefix(lines[i], "gzip:"))
					continue;
				g_auto(GStrv) cols = g_strsplit_set(lines[i], " \t", -1);
				uint64_t nums[4] = { 0 };
				int n = 0;
				for (int c = 0; cols[c] != NULL && n < 4; c++) {
					if (*cols[c] == '\0' || !g_ascii_isdigit(cols[c][0]))
						continue;
					nums[n++] = g_ascii_strtoull(cols[c], NULL, 10);
				}
				if (n >= 2 && nums[1] > 0) {
					rfx_proc_result_clear(&res);
					return nums[1];
				}
			}
		}
		break;
	}
	case RFX_BLED_XZ:
	case RFX_BLED_LZMA: {
		char *argv[] = { (char*)"xz", (char*)"--robot", (char*)"--list",
		                 (char*)path, NULL };
		ok = rfx_run(argv, NULL, &res, NULL);
		if (ok && res.std_out != NULL) {
			/* `totals` line: totals <streams> <blocks> <compressed>
			 * <uncompressed> ... — take the 5th tab-separated field. */
			g_auto(GStrv) lines = g_strsplit(res.std_out, "\n", -1);
			for (int i = 0; lines[i] != NULL; i++) {
				if (!g_str_has_prefix(lines[i], "totals\t")) continue;
				g_auto(GStrv) cols = g_strsplit(lines[i], "\t", -1);
				if (g_strv_length(cols) > 4) {
					uint64_t v = g_ascii_strtoull(cols[4], NULL, 10);
					rfx_proc_result_clear(&res);
					return v;
				}
			}
		}
		break;
	}
	case RFX_BLED_ZSTD: {
		char *argv[] = { (char*)"zstd", (char*)"-lv", (char*)path, NULL };
		ok = rfx_run(argv, NULL, &res, NULL);
		if (ok && res.std_out != NULL) {
			/* The listing is on stdout: "Decompressed Size: 3.00 MiB
			 * (3145752 B)". */
			const char *p = strstr(res.std_out, "Decompressed Size:");
			if (p == NULL) p = strstr(res.std_err ? res.std_err : "", "Decompressed Size:");
			while (p != NULL) {
				const char *open = strchr(p, '(');
				if (open == NULL) break;
				uint64_t v = g_ascii_strtoull(open + 1, NULL, 10);
				if (v > 0) {
					rfx_proc_result_clear(&res);
					return v;
				}
				break;
			}
		}
		break;
	}
	case RFX_BLED_ZIP: {
		/* `unzip -Z -l` prints one line per member: mode, version,
		 * length, ... and a footer with the totals. A disk-image zip has
		 * one member, so the per-member length is the image size. */
		char *argv[] = { (char*)"unzip", (char*)"-Z", (char*)"-l",
		                 (char*)path, NULL };
		ok = rfx_run(argv, NULL, &res, NULL);
		if (ok && res.std_out != NULL) {
			g_auto(GStrv) lines = g_strsplit(res.std_out, "\n", -1);
			for (int i = 0; lines[i] != NULL; i++) {
				/* Member rows start with a mode like "-rw-rw-r--". */
				if (lines[i][0] != '-') continue;
				g_auto(GStrv) cols = g_strsplit_set(lines[i], " \t", -1);
				int field = 0;
				for (int c = 0; cols[c] != NULL; c++) {
					if (*cols[c] == '\0') continue;
					if (field++ == 3) {
						uint64_t v = g_ascii_strtoull(cols[c], NULL, 10);
						if (v > 0) {
							rfx_proc_result_clear(&res);
							return v;
						}
					}
				}
			}
		}
		break;
	}
	default:
		break;
	}
	(void)ok;
	rfx_proc_result_clear(&res);
	return 0;
}

/* ----------------------------------------------------------------------- */
/* Streaming pump                                                          */
/* ----------------------------------------------------------------------- */
/*
 * Spawn the decoder, hand each stdout chunk to `sink` in order and stop as
 * soon as the sink refuses data or the user cancels. `sink` receives the byte
 * offset within the decompressed stream so the caller does not have to keep
 * its own counter.
 */
bool rfx_decompress_stream(const char *path, int compression,
                           RfxStreamSink sink, gpointer sink_ud,
                           RfxCancel *cancel)
{
	g_return_val_if_fail(path != NULL && sink != NULL, false);

	g_autoptr(GPtrArray) argv = build_argv(path, compression);
	if (argv == NULL)
		return rfx_fail(ERR_MISSING_TOOL,
		                "Cannot decode the %s image '%s': the container is not "
		                "supported or holds more than one member",
		                rfx_compression_name(compression), path);

	g_autofree char *tool_path = g_find_program_in_path((const char*)argv->pdata[0]);
	if (tool_path == NULL)
		return rfx_fail(ERR_MISSING_TOOL,
		                "Install '%s' to write %s-compressed images",
		                (const char*)argv->pdata[0],
		                rfx_compression_name(compression));
	g_ptr_array_index(argv, 0) = g_strdup(tool_path);

	g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(
		G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE);
	g_subprocess_launcher_unsetenv(launcher, "LD_PRELOAD");

	GError *err = NULL;
	g_autoptr(GSubprocess) proc = g_subprocess_launcher_spawnv(
		launcher, (const gchar *const *)argv->pdata, &err);
	if (proc == NULL) {
		bool r = rfx_fail(ERR_MISSING_TOOL, "Could not start '%s': %s",
		                  (const char*)argv->pdata[0],
		                  err != NULL ? err->message : "unknown error");
		g_clear_error(&err);
		return r;
	}

	GInputStream *out = g_subprocess_get_stdout_pipe(proc);
	GInputStream *errp = g_subprocess_get_stderr_pipe(proc);
	const size_t chunk = 1024 * 1024;
	g_autofree uint8_t *buf = g_malloc(chunk);
	uint64_t offset = 0;
	bool ok = true;

	for (;;) {
		if (rfx_cancel_requested(cancel)) {
			g_subprocess_force_exit(proc);
			g_subprocess_wait(proc, NULL, NULL);
			rfx_fail(ERR_CANCELLED, "Cancelled by user");
			return false;
		}
		ssize_t r = g_input_stream_read(out, buf, chunk, NULL, NULL);
		if (r < 0) {
			rfx_fail(ERR_READ_FAULT, "Read error while decompressing '%s'", path);
			ok = false;
			break;
		}
		if (r == 0)
			break;
		if (!sink(buf, (size_t)r, offset, sink_ud)) {
			ok = false;
			/* The sink already set a specific error. */
			g_subprocess_force_exit(proc);
			g_subprocess_wait(proc, NULL, NULL);
			return false;
		}
		offset += (uint64_t)r;
	}

	/* Drain stderr so the child cannot block on a full pipe and so the
	 * final status message has the decoder's own explanation. */
	gsize err_len = 0;
	g_autofree uint8_t *errbuf = g_malloc(8192);
	if (errp != NULL)
		g_input_stream_read_all(errp, errbuf, 8191, &err_len, NULL, NULL);
	errbuf[MIN(err_len, (gsize)8191)] = '\0';

	if (err_len > 0)
		uprintfd("| %s", (const char*)errbuf);

	GError *wait_err = NULL;
	bool waited = g_subprocess_wait_check(proc, NULL, &wait_err);
	if (!waited) {
		int status = g_subprocess_get_if_exited(proc)
		             ? g_subprocess_get_exit_status(proc) : -1;
		rfx_fail(ERR_READ_FAULT, "Decompressing '%s' failed (%s, exit %d)%s%s",
		         path, rfx_compression_name(compression), status,
		         errbuf[0] != '\0' ? ": " : "",
		         errbuf[0] != '\0' ? (const char*)errbuf
		         : (wait_err != NULL ? wait_err->message : ""));
		g_clear_error(&wait_err);
		ok = false;
	}
	return ok;
}

/* ----------------------------------------------------------------------- */
/* ZIP                                                                     */
/* ----------------------------------------------------------------------- */
/*
 * `unzip -p` writes every member to stdout. A disk image zip holds exactly one
 * file, so anything else is ambiguous and better refused than silently
 * concatenating two images. This helper is also used to sniff magic bytes in
 * iso_scan.c (`PK\003\004`).
 */
bool rfx_zip_is_single_member(const char *path)
{
	return zip_single_member(path, NULL);
}
