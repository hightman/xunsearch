/**
 * Import exchangeable index data into Xapian::WritableDatabase
 * Read the data from a binary file or <stdin> directly, and without any header comparation or version check.
 *
 * $Id: $
 */

#ifdef HAVE_CONFIG_H
#    include "config.h"
#endif

#include <stdio.h>
#include <signal.h>
#include <fcntl.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <sys/stat.h>
#include <map>
#include <vector>
#include <set>
#include <cmath>
#include <unistd.h>
#include <xapian.h>
#include <xapian/unicode.h>
#include <scws/scws.h>

#include "flock.h"
#include "pcntl.h"
#include "log.h"
#include "xs_cmd.h"
#include "import.h"
#include "global.h"

/* global flag settings */
#define	FLAG_CORRECTION		0x01
#define	FLAG_TRANSACTION	0x02
#define	FLAG_FORCE			0x04
#define	FLAG_COMMITTING		0x08	// committing...
#define	FLAG_TERMINATED		0x10	// terminated after comitting
#define	FLAG_STDIN			0x20	// read data from stdin <need not lock>
#define	FLAG_HEADER			0x40	// file has import header
#define	FLAG_HEADER_ONLY	0x80	// only show the header
#define	FLAG_ARCHIVE		0x100	// there is archive database
#define	FLAG_DEFAULT_DB		0x200	// is the dbname equal to db

/* fetch result type */
#define	FETCH_ABORT			-1		// error break
#define	FETCH_DIRTY			0		// invalid cmd
#define	FETCH_ADD			1		// add
#define	FETCH_UPDATE		2		// update
#define	FETCH_DELETE		3		// delete
#define	FETCH_SKIP			4		// number limit
#define	FETCH_SYNONYMS		5		// synonyms
#define	FETCH_VALUES		6		// set/increase values only
#define	FETCH_FIELD			7		// whole field operation
#define	FETCH_FAILED		8		// request read but not applied (invalid or failed)

#define	HAVE_SYNONYMS_STEM	1		// support stemmer in synonyms

using std::string;

/* local global variables */
static char *prog_name;
static int flag, fd, num_skip, bytes_read;
static int total, total_update, total_delete, total_add, archive_delete;
static int total_synonyms;
static int total_values, values_applied, values_missing;
static int field_ops, field_changed;
static int batch_limit = DEFAULT_COMMIT_NUMBER;	// documents per commit
static int batch_docs;	// documents added/updated/deleted since last commit (value-only requests are counted by pending_values)

static Xapian::WritableDatabase database, archive, *syn_db;
static Xapian::TermGenerator indexer;
static Xapian::Stem stemmer;
static Xapian::SimpleStopper stopper;

/**
 * Pending value changes of CMD_INDEX_REQUEST_VALUES.
 * They are merged by document(id term) & value slot within a batch, and applied once
 * before committing (or before the same document is deleted), so that a hot document
 * increased hundreds of times in one batch costs only one read-modify-write.
 */
struct value_op {
	bool has_set;	// there is a `set' (applied before incr)
	bool numeric;	// the set value is numeric (sortable serialised)
	string set;		// raw set value, empty to remove the value
	double incr;	// accumulated increment (after the last set)

	value_op() : has_set(false), numeric(false), incr(0) { }
};
typedef std::map<int, value_op> value_ops;
static std::map<string, value_ops> pending_values;

/**
 * Source database(s) of a rebuilding database (xxx.re): the live one, opened read-only.
 * Kept values (counters) are fetched from it, because the rebuilding database starts empty.
 * Value changes for documents not yet re-added are stashed as metadata of the rebuilding database,
 * and merged when the document arrives.
 */
static Xapian::Database source_db;
static bool has_source = false;
static bool has_stash = false;	// there may be stashed changes in the rebuilding database
#define	STASH_PREFIX	"\x01incr\x01"

/**
 * Counter slots known by the server (metadata of the main database: "idvno:vno,vno...").
 * A slot is registered when a client marks it with CMD_VALUE_FLAG_KEEP. On full update, registered
 * slots which are not mentioned by the request at all are kept from the old document, so that a
 * client which does not know the counter fields (old SDK, old ini file) can not wipe them.
 */
#define	COUNTERS_KEY	"\x01" "counters"
static std::set<int> counter_vnos;
static int id_vno = -1;				// value slot of the primary key, learned together with the counters
static bool counters_dirty = false;

/**
 * Resume point saved inside the transaction of main database: "token:number of processed requests".
 * The token identifies the import file (saved in its header). The number in file header is written
 * after committing and not synced, so it may fall behind after a crash, this one never does.
 */
#define	RESUME_KEY		"\x01" "resume"
static string resume_token;
static int resume_saved = -1;
static bool skip_auto = false;		// the number to skip comes from the import file, not from command line
static bool archive_missing = false;	// there is not archive database at all
static bool commit_failed = false;	// committing of main database failed, nothing more can be done by this process

/**
 * Journal of the archive database.
 * Changes to the archive (removed documents, absolute new values) of a batch are collected here,
 * saved as metadata of the main database inside its transaction, and applied to the archive after
 * the main database has been committed. Every entry is idempotent, so a crash at any point is
 * recovered by applying the saved journal again on next startup, and nothing is applied twice.
 */
struct archive_ent {
	bool deleted;					// document(s) removed from archive
	std::map<int, string> vals;		// vno => new raw value (empty to remove the value)

	archive_ent() : deleted(false) { }
};
typedef std::map<string, archive_ent> archive_journal;
static archive_journal ajournal;
static archive_journal ajournal_saved;	// what is saved in the main database (committed, to be applied to archive)
#define	AJOURNAL_KEY	"\x01" "ajournal"

struct stash_val {
	bool has_set;	// there is a `set' before the increments
	bool clear;		// the set is to remove the value
	double set;
	double incr;

	stash_val() : has_set(false), clear(false), set(0), incr(0) { }
};

/**
 * Parse stashed changes: lines of "vno=incr", "vno:set=incr" or "vno:=incr"(value removed)
 */
static void stash_parse(const string &data, std::map<int, stash_val> &out)
{
	const char *ptr = data.c_str();
	while (*ptr != '\0') {
		char *end;
		stash_val sv;
		int vno = (int) strtol(ptr, &end, 10);
		if (*end == ':') {
			sv.has_set = true;
			if (end[1] == '=') {
				sv.clear = true;
				end++;
			} else {
				sv.set = strtod(end + 1, &end);
			}
		}
		if (*end != '=') break;
		sv.incr = strtod(end + 1, &end);
		out[vno] = sv;
		if (*end != '\n') break;
		ptr = end + 1;
	}
}

/**
 * Stash the changes of a document which is not in the rebuilding database yet
 */
static void stash_values(const string &term, const value_ops &ops)
{
	std::map<int, stash_val> acc;
	string key = STASH_PREFIX + term, data;
	char buf[96];

	stash_parse(database.get_metadata(key), acc);
	for (value_ops::const_iterator op = ops.begin(); op != ops.end(); ++op) {
		stash_val &sv = acc[op->first];
		if (op->second.has_set) {
			sv.has_set = true;
			sv.clear = op->second.set.empty();
			sv.set = sv.clear ? 0 : strtod(op->second.set.data(), NULL);
			sv.incr = op->second.incr;
		} else {
			sv.incr += op->second.incr;
		}
	}
	for (std::map<int, stash_val>::iterator a = acc.begin(); a != acc.end(); ++a) {
		if (!a->second.has_set) {
			if (a->second.incr == 0) continue;
			snprintf(buf, sizeof(buf), "%d=%.17g\n", a->first, a->second.incr);
		} else if (a->second.clear) {
			snprintf(buf, sizeof(buf), "%d:=%.17g\n", a->first, a->second.incr);
		} else {
			snprintf(buf, sizeof(buf), "%d:%.17g=%.17g\n", a->first, a->second.set, a->second.incr);
		}
		data += buf;
	}
	database.set_metadata(key, data);
	has_stash = true;
}

/**
 * Drop the stashed changes of a document, they are out of date once the document is
 * removed or written without keeping the old values
 */
static void stash_drop(const string &term)
{
	if (has_stash) {
		string key = STASH_PREFIX + term;
		if (!database.get_metadata(key).empty()) {
			database.set_metadata(key, string());
		}
	}
}

/**
 * Is the document in the live database (during rebuilding)
 */
static bool source_has(const string &term)
{
	try {
		return has_source && source_db.term_exists(term);
	} catch (const Xapian::Error &e) {
		return false;
	}
}

/* xapian try block */
#define	__TRY_FETCH_BEGIN__	try {
#define	__TRY_FETCH_END__	} catch (const Xapian::Error &e) { \
	log_error("xapian exception (ERROR:%s)", e.get_msg().data()); \
	rc = FETCH_FAILED; \
}

/**
 * Load user-defined scws object
 */
static scws_t load_user_scws(int multi, char *dbpath)
{
	scws_t s;
	char *ptr, fpath[256];

	if ((ptr = strrchr(dbpath, '/')) == NULL) {
		ptr = (char *) CUSTOM_DICT_FILE;
	} else {
		sprintf(fpath, "%.*s/" CUSTOM_DICT_FILE, (int) (ptr - dbpath), dbpath);
		ptr = fpath;
	}
	s = scws_new();
	scws_set_charset(s, "utf8");
	scws_set_ignore(s, SCWS_NA);
	scws_set_duality(s, SCWS_YEA);
	scws_set_rule(s, SCWS_ETCDIR "/rules.utf8.ini");
	scws_set_dict(s, SCWS_ETCDIR "/dict.utf8.xdb", SCWS_XDICT_MEM);
	scws_add_dict(s, SCWS_ETCDIR "/" CUSTOM_DICT_FILE, SCWS_XDICT_TXT);
	scws_add_dict(s, ptr, SCWS_XDICT_TXT);
	scws_set_multi(s, (multi << 12) & SCWS_MULTI_MASK);
	return s;
}

/**
 * Show version information
 */
static void show_version()
{
	printf("%s: %s/%s (data import)\n", prog_name, PACKAGE_NAME, PACKAGE_VERSION);
	exit(0);
}

/**
 * Usage help
 */
static void show_usage()
{
	printf("%s (%s/%s) - Index Data Importer\n", prog_name, PACKAGE_NAME, PACKAGE_VERSION);
	printf("Copyright (C)2007-2011 hightman, HangZhou YunSheng Network Co., Ltd.\n\n");

	printf("Usage: %s [options] [DB_dir] [Input_file]\n", prog_name);
	printf("  -H               Display header of input file only\n");
	printf("  -N               Do not use transaction\n");
	printf("  -Q               Completely quiet mode, not output any information\n");
	printf("  -S               Enable saving information for spelling correction\n");
	printf("  -V               Verbose mode, show insert/update message for each document\n");
	printf("  -d <DB>          Specify the path of the writable database\n");
	printf("  -f <file>        Specify the path of the import file (binary)\n");
	printf("  -k <num>         Set the number of documents to be skipped\n");
	printf("                   Default: read from file header (CMD_IMPORT_HEADER)\n");
	printf("  -l <num>         Set the maximum documents to be imported (Not include skipped)\n");
	printf("  -m <multi level> Set the multi level of SCWS, value range: 1-15, (default: %d)\n",
			DEFAULT_SCWS_MULTI);
	printf("                   1|2|4|8 = short|duality|zmain|zall, refer to scws documents.\n");
	printf("  -n <num>         Set the batch number of each transaction or progress report\n");
	printf("                   Default: %d\n", DEFAULT_COMMIT_NUMBER);
	printf("  -s <stopfile>    Specify the path of stop words file\n");
	printf("                   Default: none, refer to etc/stopwords.txt under install directory\n");
	printf("  -t <stemmer>     Specify the stemmer language, (default: " DEFAULT_STEMMER ")\n");
	printf("  -z <size>MB      Set the limit size of read data for each transaction, (default: %dMB)\n",
			DEFAULT_COMMIT_SIZE);
	printf("  -v               Show version information\n");
	printf("  -h               Display this help page\n\n");
	printf("The control signal during running:\n");
	printf("  Ctrl-C           Stop gracefully\n");
	printf("  Ctrl-\\           Terminate immediately\n");
	printf("  Ctrl-Z           Display progress report\n\n");
	printf("Compiled with xapian-core-scws-" XAPIAN_VERSION "\n");
	printf("Report bugs to " PACKAGE_BUGREPORT "\n");
	exit(0);
}

/**
 * Apply merged value changes to a document object (in memory)
 */
static void values_apply_doc(Xapian::Document &doc, const value_ops &ops)
{
	for (value_ops::const_iterator op = ops.begin(); op != ops.end(); ++op) {
		if (op->second.has_set) {
			if (op->second.set.empty()) {
				doc.remove_value(op->first);
			} else if (!op->second.numeric) {
				doc.add_value(op->first, op->second.set);
			} else {
				doc.add_value(op->first, Xapian::sortable_serialise(strtod(op->second.set.data(), NULL)));
			}
		}
		if (op->second.incr != 0) {
			string old = doc.get_value(op->first);
			double val = (old.empty() ? 0 : Xapian::sortable_unserialise(old)) + op->second.incr;
			if (std::isfinite(val)) {
				doc.add_value(op->first, Xapian::sortable_serialise(val));
			}
		}
	}
}

/**
 * Apply merged value changes to the main database
 * The document is read & replaced immediately without opening any other document between them,
 * so the backend only rewrites the changed value slots (terms & positions are untouched).
 * @return number of documents changed
 */
static int values_apply_db(Xapian::WritableDatabase &db, const string &term, const value_ops &ops)
{
	int num = 0;
	std::vector<Xapian::docid> ids;

	if (term.empty()) {
		return 0;	// empty term means all documents to the backend
	}
	for (Xapian::PostingIterator it = db.postlist_begin(term); it != db.postlist_end(term); ++it) {
		ids.push_back(*it);
	}
	for (size_t i = 0; i < ids.size(); i++) {
		Xapian::Document doc = db.get_document(ids[i]);
		values_apply_doc(doc, ops);
		db.replace_document(ids[i], doc);
		num++;
	}
	return num;
}

/**
 * Is the document in the archive database (as of the current batch)
 */
static bool archive_has(const string &term)
{
	if (!(flag & FLAG_ARCHIVE) || term.empty()) {
		return false;
	}
	archive_journal::iterator it = ajournal.find(term);
	if (it != ajournal.end() && it->second.deleted) {
		return false;
	}
	return archive.term_exists(term);
}

/**
 * Get the document from archive, with the changes of current batch
 */
static bool archive_get(const string &term, Xapian::Document &doc)
{
	if (!(flag & FLAG_ARCHIVE) || term.empty()) {
		return false;
	}
	archive_journal::iterator it = ajournal.find(term);
	if (it != ajournal.end() && it->second.deleted) {
		return false;
	}
	Xapian::PostingIterator pi = archive.postlist_begin(term);
	if (pi == archive.postlist_end(term)) {
		return false;
	}
	doc = archive.get_document(*pi);
	if (it != ajournal.end()) {
		for (std::map<int, string>::iterator v = it->second.vals.begin(); v != it->second.vals.end(); ++v) {
			if (v->second.empty()) {
				doc.remove_value(v->first);
			} else {
				doc.add_value(v->first, v->second);
			}
		}
	}
	return true;
}

/**
 * Remove the document from archive (journaled)
 */
static void archive_remove(const string &term)
{
	archive_ent &ent = ajournal[term];
	ent.deleted = true;
	ent.vals.clear();
	archive_delete++;
}

/**
 * Apply merged value changes to the archive database (journaled as absolute values)
 */
static int values_apply_archive(const string &term, const value_ops &ops)
{
	Xapian::Document doc;

	if (!archive_get(term, doc)) {
		return 0;
	}
	values_apply_doc(doc, ops);
	archive_ent &ent = ajournal[term];
	for (value_ops::const_iterator op = ops.begin(); op != ops.end(); ++op) {
		ent.vals[op->first] = doc.get_value(op->first);
	}
	return 1;
}

/**
 * Pack/Unpack the archive journal
 * entry: termlen(u32) term deleted(u8) count(u32) { vno(u32) len(u32) value }
 */
static inline void pack_u32(string &out, unsigned int v)
{
	out.append((const char *) &v, sizeof(v));
}

static inline bool unpack_u32(const string &in, size_t &pos, unsigned int &v)
{
	if (pos + sizeof(v) > in.size()) return false;
	memcpy(&v, in.data() + pos, sizeof(v));
	pos += sizeof(v);
	return true;
}

static string ajournal_pack(const archive_journal &j)
{
	string out;
	for (archive_journal::const_iterator it = j.begin(); it != j.end(); ++it) {
		pack_u32(out, it->first.size());
		out += it->first;
		out += it->second.deleted ? '\1' : '\0';
		pack_u32(out, it->second.vals.size());
		for (std::map<int, string>::const_iterator v = it->second.vals.begin(); v != it->second.vals.end(); ++v) {
			pack_u32(out, (unsigned int) v->first);
			pack_u32(out, v->second.size());
			out += v->second;
		}
	}
	return out;
}

static void ajournal_unpack(const string &in, archive_journal &j)
{
	size_t pos = 0;
	unsigned int len, num, vno;

	while (unpack_u32(in, pos, len) && pos + len + 1 <= in.size()) {
		archive_ent &ent = j[in.substr(pos, len)];
		pos += len;
		ent.deleted = in[pos++] != '\0';
		if (!unpack_u32(in, pos, num)) break;
		while (num > 0 && unpack_u32(in, pos, vno) && unpack_u32(in, pos, len) && pos + len <= in.size()) {
			ent.vals[(int) vno] = in.substr(pos, len);
			pos += len;
			num--;
		}
		if (num > 0) break;
	}
}

/**
 * Apply the journal to archive database & commit it
 * @param failed entries failed to apply, they should be kept in the journal and tried again
 */
static void ajournal_apply(const archive_journal &j, archive_journal &failed)
{
	std::vector<Xapian::docid> ids;

	for (archive_journal::const_iterator it = j.begin(); it != j.end(); ++it) {
		if (it->first.empty()) {
			continue;
		}
		try {
			ids.clear();
			if (it->first.size() == 1 + sizeof(Xapian::docid) && it->first[0] == '\0') {
				// entry of whole field operation, keyed by docid
				Xapian::docid did;
				memcpy(&did, it->first.data() + 1, sizeof(did));
				ids.push_back(did);
			} else {
				for (Xapian::PostingIterator pi = archive.postlist_begin(it->first); pi != archive.postlist_end(it->first); ++pi) {
					ids.push_back(*pi);
				}
			}
			for (size_t i = 0; i < ids.size(); i++) {
				if (it->second.deleted) {
					archive.delete_document(ids[i]);
					continue;
				}
				Xapian::Document doc = archive.get_document(ids[i]);
				for (std::map<int, string>::const_iterator v = it->second.vals.begin(); v != it->second.vals.end(); ++v) {
					if (v->second.empty()) {
						doc.remove_value(v->first);
					} else {
						doc.add_value(v->first, v->second);
					}
				}
				archive.replace_document(ids[i], doc);
			}
		} catch (const Xapian::DocNotFoundError &e) {
			// the document has gone, nothing to do
		} catch (const Xapian::Error &e) {
			log_error("xapian exception on archive journal (ID:%s, ERROR:%s)",
					it->first[0] == '\0' ? "#docid" : it->first.data() + 1, e.get_msg().data());
			failed[it->first] = it->second;
		}
	}
	archive.commit();
}

/**
 * Counter slots known by the server: "idvno:vno,vno..."
 */
static void counters_parse(const string &in)
{
	const char *ptr = in.c_str();
	char *end;
	long v = strtol(ptr, &end, 10);

	if (end == ptr || *end != ':') {
		return;
	}
	if (id_vno < 0 && v >= 0 && v < XS_DATA_VNO) {
		id_vno = (int) v;
	}
	for (ptr = end + 1; *ptr != '\0'; ptr = (*end == ',') ? end + 1 : end) {
		v = strtol(ptr, &end, 10);
		if (end == ptr) break;
		if (v >= 0 && v < XS_DATA_VNO) counter_vnos.insert((int) v);
	}
}

static string counters_pack()
{
	char buf[16];
	string out;

	snprintf(buf, sizeof(buf), "%d:", id_vno);
	out = buf;
	for (std::set<int>::const_iterator it = counter_vnos.begin(); it != counter_vnos.end(); ++it) {
		snprintf(buf, sizeof(buf), it == counter_vnos.begin() ? "%d" : ",%d", *it);
		out += buf;
	}
	return out;
}

static inline void counters_add(int vno, int idv)
{
	if (vno < 0 || vno >= XS_DATA_VNO || idv < 0 || idv >= XS_DATA_VNO || vno == idv) {
		return;
	}
	if (counter_vnos.insert(vno).second || id_vno != idv) {
		id_vno = idv;
		counters_dirty = true;
	}
}

/**
 * Apply & remove pending value changes of one document
 */
static void values_apply_term(const string &term)
{
	std::map<string, value_ops>::iterator it = pending_values.find(term);

	if (it == pending_values.end()) {
		return;
	}
	try {
		// normally a document lives in only one of them, but duplicated ids (added twice) may be in both
		int num = values_apply_db(database, it->first, it->second);
		num += values_apply_archive(it->first, it->second);
		if (num > 0) {
			values_applied += num;
		} else if (source_has(it->first)) {
			stash_values(it->first, it->second);
		} else {
			values_missing++;
			log_info("~skip values of missing document (ID:%s)", it->first.data() + 1);
		}
	} catch (const Xapian::Error &e) {
		log_error("xapian exception on values (ID:%s, ERROR:%s)", it->first.data() + 1, e.get_msg().data());
	}
	pending_values.erase(it);
}

/**
 * Copy the kept value slots from the old document into the new one
 * @param term id term
 * @param doc new document
 * @param keeps vno => fallback value (used when there is not old document, empty to skip)
 */
static void values_keep(const string &term, Xapian::Document &doc, const std::map<int, string> &keeps)
{
	Xapian::Document old;
	bool found = false;
	Xapian::PostingIterator it;

	if ((it = database.postlist_begin(term)) != database.postlist_end(term)) {
		old = database.get_document(*it);
		found = true;
	} else if (archive_get(term, old)) {
		found = true;
	}
	if (!found && has_source) {
		// rebuilding: take the values from the live database
		try {
			if ((it = source_db.postlist_begin(term)) != source_db.postlist_end(term)) {
				old = source_db.get_document(*it);
				found = true;
			}
		} catch (const Xapian::Error &e) {
			log_error("failed to read kept values from source database (ID:%s, ERROR:%s)", term.data() + 1, e.get_msg().data());
		}
	}
	for (std::map<int, string>::const_iterator k = keeps.begin(); k != keeps.end(); ++k) {
		if (found) {
			string val = old.get_value(k->first);
			if (!val.empty()) {
				doc.add_value(k->first, val);
			}
		} else if (!k->second.empty()) {
			doc.add_value(k->first, Xapian::sortable_serialise(strtod(k->second.data(), NULL)));
		}
	}
	if (has_stash) {
		// changes arrived before this document during rebuilding
		string key = STASH_PREFIX + term;
		string data = database.get_metadata(key);
		if (!data.empty()) {
			std::map<int, stash_val> acc;
			stash_parse(data, acc);
			for (std::map<int, stash_val>::iterator a = acc.begin(); a != acc.end(); ++a) {
				if (keeps.find(a->first) == keeps.end()) continue;
				double val = 0;
				if (a->second.has_set) {
					if (a->second.clear) {
						doc.remove_value(a->first);
						if (a->second.incr == 0) continue;
					} else {
						val = a->second.set;
					}
				} else {
					string cur = doc.get_value(a->first);
					if (!cur.empty()) val = Xapian::sortable_unserialise(cur);
				}
				doc.add_value(a->first, Xapian::sortable_serialise(val + a->second.incr));
			}
			database.set_metadata(key, string());
		}
	}
}

/**
 * Apply all pending value changes (called before committing)
 */
static void values_apply_all()
{
	while (!pending_values.empty()) {
		values_apply_term(pending_values.begin()->first);
	}
}

/**
 * inline function to commit transaction or flush data
 */
static inline void batch_committed(int reopen)
{
	bool has_journal, main_ok = true;

	if (commit_failed) {
		return;
	}
	flag |= FLAG_COMMITTING;
	values_apply_all();
	batch_docs = 0;
	has_journal = !ajournal.empty();
	try {
		if (has_journal) {
			database.set_metadata(AJOURNAL_KEY, ajournal_pack(ajournal));
		}
		if (counters_dirty) {
			database.set_metadata(COUNTERS_KEY, counters_pack());
		}
		if (!resume_token.empty() && total > num_skip && total != resume_saved) {
			char tmp[24];
			snprintf(tmp, sizeof(tmp), ":%d", total);
			database.set_metadata(RESUME_KEY, resume_token + tmp);
		}
		// FIXME: empty committion may cause XAPIAN internal error
		if (reopen == 0 && (flag & FLAG_ARCHIVE) && total_synonyms > 0) {
			archive.commit();
		}
		if (flag & FLAG_TRANSACTION) {
			database.commit_transaction();
		} else {
			database.commit();
		}
		counters_dirty = false;
		resume_saved = total;

		// save new number of skip
		if ((flag & FLAG_HEADER) && total > num_skip) {
			off_t off = lseek(fd, 0, SEEK_CUR);
			lseek(fd, sizeof(XS_CMD) + offsetof(struct xs_import_hdr, proc_num), SEEK_SET);
			write(fd, &total, sizeof(total));
			lseek(fd, off, SEEK_SET);
		}
	} catch (const Xapian::Error &e) {
		log_error("xapian exception on committing (ERROR:%s)", e.get_msg().data());
		main_ok = false;
	} catch (...) {
		main_ok = false;
	}
	if (!main_ok) {
		// Nothing of this batch is saved, neither is the position. Going on would save a later position
		// and lose this batch for ever, so stop here: the file is kept and tried again from the saved position.
		ajournal = ajournal_saved;
		commit_failed = true;
		flag |= FLAG_TERMINATED;
		try {
			database.cancel_transaction();
		} catch (...) {
		}
		log_error("failed to commit, abort and leave the rest to next run (PROC_SAVED:%d)", resume_saved < 0 ? num_skip : resume_saved);
	} else if (has_journal) {
		// the main database is committed with the journal, now bring the archive up to date.
		// On failure the journal (or its failed entries) is kept and tried again with next batch.
		ajournal_saved = ajournal;
		if (flag & FLAG_ARCHIVE) {
			try {
				archive_journal failed;
				ajournal_apply(ajournal, failed);
				database.set_metadata(AJOURNAL_KEY, failed.empty() ? string() : ajournal_pack(failed));
				database.commit();
				if (!failed.empty()) {
					log_error("archive journal partially applied, keep to retry (FAILED:%d)", (int) failed.size());
				}
				ajournal.swap(failed);
				ajournal_saved = ajournal;
			} catch (const Xapian::Error &e) {
				log_error("xapian exception on archive journal, keep to retry (ERROR:%s)", e.get_msg().data());
			}
		}
	}
	try {
		if ((flag & FLAG_TRANSACTION) && reopen && !commit_failed) {
			database.begin_transaction();
		}
	} catch (const Xapian::Error &e) {
		log_error("xapian exception (ERROR:%s)", e.get_msg().data());
	}
	flag ^= FLAG_COMMITTING;
}


/**
 * Collect a batch of changes of a whole field operation from one database
 * Both value streams are ordered by docid, so they are merged without opening any document.
 * @param dst target value slot
 * @param src source value slot to copy from, -1 to clear the target
 * @param from the docid to start from
 * @param limit max number of changes to collect
 * @param out docid => new value of target slot (empty to remove), only for documents to be changed
 * @return the docid to continue from, 0 if finished
 */
typedef std::vector<std::pair<Xapian::docid, string> > field_changes;

static Xapian::docid field_collect(Xapian::Database &db, int dst, int src, Xapian::docid from, size_t limit, field_changes &out)
{
	Xapian::ValueIterator d = db.valuestream_begin(dst), de = db.valuestream_end(dst);
	Xapian::ValueIterator s, se;

	if (src >= 0) {
		s = db.valuestream_begin(src);
		se = db.valuestream_end(src);
	}
	if (from > 1) {
		if (d != de) d.skip_to(from);
		if (s != se) s.skip_to(from);
	}
	while (d != de || s != se) {
		if (out.size() >= limit) {
			if (d == de) return s.get_docid();
			if (s == se) return d.get_docid();
			return d.get_docid() < s.get_docid() ? d.get_docid() : s.get_docid();
		}
		if (s == se || (d != de && d.get_docid() < s.get_docid())) {
			out.push_back(std::make_pair(d.get_docid(), string()));
			++d;
		} else if (d == de || s.get_docid() < d.get_docid()) {
			out.push_back(std::make_pair(s.get_docid(), *s));
			++s;
		} else {
			if (*d != *s) {
				out.push_back(std::make_pair(s.get_docid(), *s));
			}
			++d;
			++s;
		}
	}
	return 0;
}

/**
 * Whole field operation: clear a value slot, or overwrite it with another slot, for every document.
 * Everything before it is committed first, then the changes are collected & committed batch by batch
 * (the databases are never modified while their value streams are being read). Each change is an
 * absolute value taken from the document itself, so running it again after a crash is harmless.
 * @return number of documents changed, -1 if it was interrupted (it must be run again from the beginning)
 */
static int field_op(int dst, int src)
{
	int num = 0;
	Xapian::docid from;
	field_changes changes;

	if (dst < 0 || dst >= XS_DATA_VNO || src >= XS_DATA_VNO || src == dst) {
		log_notice("skip invalid field operation (DST:%d, SRC:%d)", dst, src);
		return 0;
	}
	batch_committed(1);
	if (flag & FLAG_TERMINATED) {
		return -1;
	}
	try {
		// main database
		from = 1;
		do {
			changes.clear();
			from = field_collect(database, dst, src, from, batch_limit, changes);
			for (size_t i = 0; i < changes.size(); i++) {
				Xapian::Document doc = database.get_document(changes[i].first);
				if (changes[i].second.empty()) {
					doc.remove_value(dst);
				} else {
					doc.add_value(dst, changes[i].second);
				}
				database.replace_document(changes[i].first, doc);
				num++;
			}
			batch_committed(1);
			if (flag & FLAG_TERMINATED) {
				return -1;
			}
		} while (from != 0);

		// archive database (journaled by docid, which is stable until the archive is compacted)
		from = (flag & FLAG_ARCHIVE) ? 1 : 0;
		while (from != 0) {
			changes.clear();
			from = field_collect(archive, dst, src, from, batch_limit, changes);
			for (size_t i = 0; i < changes.size(); i++) {
				string key(1, '\0');
				key.append((const char *) &changes[i].first, sizeof(Xapian::docid));
				ajournal[key].vals[dst] = changes[i].second;
				num++;
			}
			batch_committed(1);
			if (flag & FLAG_TERMINATED) {
				return -1;
			}
		}
	} catch (const Xapian::Error &e) {
		// keep what has been done, the operation is run again by next process
		log_error("whole field operation failed, partly done (DST:%d, SRC:%d, DOCS:%d, ERROR:%s)",
				dst, src, num, e.get_msg().data());
		batch_committed(1);
		flag |= FLAG_TERMINATED;
		return -1;
	}
	return num;
}

/**
 * Signal handlers should be compiled in C-style
 */
#ifdef __cplusplus
extern "C" {
#endif

/**
 * Termination handler
 */
int signal_term(int sig)
{
	log_alert("caught %ssignal[%d], try to save uncommitted data",
			(sig == SIGTERM ? "" : "exceptional "), sig);
	if (flag & FLAG_COMMITTING) {
		log_info("signal received during committing, waiting for the end");
		flag |= FLAG_TERMINATED;
		return SIGNAL_TERM_LATER;
	} else if (sig == SIGTERM) {
		// commit at the next request boundary by the main loop, the pending data may be in the middle of changing
		flag |= FLAG_TERMINATED;
		return SIGNAL_TERM_LATER;
	} else {
		if (pending_values.empty() && ajournal.empty()) {
			batch_committed(0);
		} else {
			log_alert("uncommitted batch is discarded and will be retried");
		}
		log_alert("interrupted (ADD:%d, UPDATE:%d, DELETE:%d[%d], SYNONYMS:%d, PROC_TOTAL:%d, DB_TOTAL:%d)",
				total_add, total_update, total_delete, archive_delete, total_synonyms,
				total, database.get_doccount());

		if (!(flag & FLAG_STDIN)) {
			FLOCK_UN(fd);
			close(fd);
		}
		return -1;
	}
}

/**
 * Child process reaper
 */
void signal_child(pid_t pid, int status)
{
	log_info("child process exit (PID:%d, STATUS:%d)", pid, status);
}

/**
 * Shutdown gracefully
 */
void signal_int()
{
	log_alert("caught SIGINT, shutdown gracefully");
	flag |= FLAG_TERMINATED;
}

/**
 * Reload handler
 */
void signal_reload(int sig)
{
	log_printf("importing progress (ADD:%d, UPDATE:%d, DELETE:%d[%d], SYNONYMS:%d, PROC_TOTAL:%d, DB_TOTAL:%d)",
			total_add, total_update, total_delete, archive_delete, total_synonyms,
			total, database.get_doccount());
}

#ifdef __cplusplus
}
#endif

/**
 * Unicode range for CJK characters
 */
#define	UNICODE_CJK(x)	(((x)>=0x2e80 && (x)<=0x2eff)				\
    || ((x)>=0x3000 && (x)<=0xa71f)	|| ((x)>=0xac00 && (x)<=0xd7af)	\
    || ((x)>=0xf900 && (x)<=0xfaff)	|| ((x)>=0xff00 && (x)<=0xffef)	\
    || ((x)>=0x20000 && (x)<=0x2a6df) || ((x)>=0x2f800 && (x)<=0x2fa1f))

/**
 * check requirement of stemmer
 * @param term
 * @return 
 */
static inline bool should_stem(const string &term)
{
	const unsigned int SHOULD_STEM_MASK =
			(1 << Xapian::Unicode::LOWERCASE_LETTER) |
			(1 << Xapian::Unicode::TITLECASE_LETTER) |
			(1 << Xapian::Unicode::MODIFIER_LETTER) |
			(1 << Xapian::Unicode::OTHER_LETTER);
	Xapian::Utf8Iterator u(term);
	bool should = (!UNICODE_CJK(*u) && ((SHOULD_STEM_MASK >> Xapian::Unicode::get_category(*u)) & 1));
	return should;
}

/**
 * read input data from fd(maybe <stdin>)
 * @return integer Upon successful completion, returns zero. Otherwise, -1 is returned.
 */
static int data_read(void *buf, int len)
{
	int n, retry = 5;
	bytes_read += len; // Add byte first, len maybe changed later
	do {
		n = read(fd, buf, len);
		if (n >= len) {
			break;
		}
		if (n == 0) {
			log_notice("reach the end of file (EXPECTED:%d, ACTUAL:0)", len);
			return -1;
		} else if (n > 0) {
			buf = (char *) buf + n;
			len -= n;
			continue;
		} else if ((errno != EINTR && errno != EAGAIN) || (flag & FLAG_TERMINATED)) {
			retry = 0;
			break;
		}
		usleep(20000);
	} while (--retry);

	if (retry == 0) {
		log_error("failed to read data (ERROR:%s)", strerror(errno));
		return -1;
	}

	return 0;
}

/**
 * Read header of import file
 * @return 0 on success, -1 on error
 */
static int header_read(struct xs_import_hdr *hdr)
{
	XS_CMD cmd;

	if (flag & FLAG_STDIN) {
		return 0;
	}

	if (data_read(&cmd, sizeof(cmd)) < 0) {
		return -1;
	}

	if (cmd.cmd != CMD_IMPORT_HEADER) {
		lseek(fd, 0, SEEK_SET);
	} else {
		char *buf;
		int size = XS_CMD_BUFSIZE(&cmd);

		buf = (char *) malloc(size);
		if (buf == NULL) {
			log_error("failed to allocate memory for header (CMD:%d, BUFSIZE:%d)", cmd.cmd, size);
			return -1;
		}
		if (data_read(buf, size) < 0) {
			return -1;
		}

		if (size > sizeof(struct xs_import_hdr)) {
			size = sizeof(struct xs_import_hdr);
		}
		memcpy(hdr, buf, size);
		free(buf);

		flag |= FLAG_HEADER;
		log_notice("get import header (PROC_NUM:%d, EFF_SIZE:%lld)", hdr->proc_num, hdr->eff_size);
	}

	return 0;
}

/**
 * Fetch a document from opened file description.
 * @return integer fetch result type
 */
static int doc_fetch()
{
	int rc, size, lsize, bufsize;
	bool only_values = false;
	int field_dst = -1, field_src = -1;
	bool has_id = false;	// the request carries the id term (otherwise `term' is just the first value, for logging)
	std::map<int, string> keeps;	// value slots kept from the old document on update
	bool bad_id = false;	// the id is empty or cut by a NUL byte (an empty term means all documents to the backend)
	int req_idv = -1;		// value slot of the primary key given by this request
	value_ops vops;			// value changes of this request, merged into pending_values on submit
	bool seen[256];			// value slots mentioned by this request
	string id_value, idterm;
	char prefix[3], *buf, *term;
	Xapian::Document doc;
	XS_CMD cmd;

	// read the first cmd header
	if (data_read(&cmd, sizeof(cmd)) < 0) {
		return FETCH_ABORT;
	}

	// check special CMD (CMD_INDEX_EXDATA) just skip, need not read the buffer
	if (cmd.cmd == CMD_INDEX_EXDATA) {
		return FETCH_DIRTY;
	}

	size = XS_CMD_BUFSIZE(&cmd);
	// just skip the import header
	if (cmd.cmd == CMD_IMPORT_HEADER) {
		struct xs_import_hdr *hdr;

		buf = (char *) malloc(size);
		if (buf == NULL) {
			log_error("failed to allocate memory for header (CMD:%d, BUFSIZE:%d)", cmd.cmd, size);
			return FETCH_ABORT;
		}
		if (data_read(buf, size) < 0) {
			free(buf);
			return FETCH_ABORT;
		}

		hdr = (struct xs_import_hdr *) buf;
		log_notice("dirty import header (PROC_NUM:%d, EFF_SIZE:%lld)", hdr->proc_num, hdr->eff_size);
		free(buf);

		return FETCH_DIRTY;
	}

	// NOTE: check valid CMD
	if (cmd.cmd != CMD_INDEX_REQUEST && cmd.cmd != CMD_INDEX_REMOVE && cmd.cmd != CMD_INDEX_SYNONYMS) {
		log_notice("invalid command, abort (CMD:%d, BUFSIZE:%d)", cmd.cmd, XS_CMD_BUFSIZE(&cmd));
		return FETCH_ABORT;
	}

	// read cmd buffer? (try to get the vno from arg2)
	buf = term = NULL;
	if (size > 0) {
		term = (char *) malloc(size + sizeof(prefix));
		if (term == NULL) {
			log_error("failed to allocate memory for command (CMD:%d, BUFSIZE:%d)", cmd.cmd, size);
			return FETCH_ABORT;
		}
		vno_to_prefix(cmd.arg2, term);
		buf = term + strlen(term);
		if (data_read(buf, size) < 0) {
			free(term);
			return FETCH_ABORT;
		}
		buf[size] = '\0';
		has_id = true;
		bad_id = strlen(buf) != (size_t) size;
	}
	memset(seen, 0, sizeof(seen));

	// set rc & size, used for: doc_end label
	// NOTE: size is reused as buffer size of doc below, keep the read size of this command in bufsize
	bufsize = size;
	rc = total < num_skip ? FETCH_SKIP : FETCH_FAILED;
	size = lsize = 0;
	buf = NULL;

	// add try block for debugging
	__TRY_FETCH_BEGIN__

			// TODO: check synonyms cmd
	if (cmd.cmd == CMD_INDEX_SYNONYMS && term != NULL) {
		if (rc == FETCH_SKIP) {
			log_info("~skip to add/del synonyms (TERM:%.*s, SKIP_LEFT:%d)",
					cmd.blen, term + 1, num_skip - total - 1);
		} else {
			if (bufsize < (int) (cmd.blen + cmd.blen1)) {
				log_error("invalid synonyms command size (SIZE:%d, BLEN:%d, BLEN1:%d)",
						bufsize, cmd.blen, cmd.blen1);
				rc = FETCH_ABORT;
				goto doc_end;
			}
			string org_term = Xapian::Unicode::tolower(string(term + 1, cmd.blen));
			string syn_term = Xapian::Unicode::tolower(string(term + cmd.blen + 1, cmd.blen1));
#ifdef HAVE_SYNONYMS_STEM
			string org_stem, syn_stem;
			if (should_stem(org_term) && org_term.find_first_of(' ') == string::npos) {
				org_stem = "Z" + stemmer(org_term);
				syn_stem = (syn_term.size() > 0 && should_stem(syn_term)) ? "Z" + stemmer(syn_term) : syn_term;
			}
#endif
			rc = FETCH_SYNONYMS;
			if (cmd.arg1 == CMD_INDEX_SYNONYMS_ADD) {
				// add
				syn_db->add_synonym(org_term, syn_term);
				log_info("+add synonym term (TERM:%s, SYNONYM:%s)", org_term.data(), syn_term.data());
#ifdef HAVE_SYNONYMS_STEM
				// stem
				if (org_stem.size() > 0) {
					syn_db->add_synonym(org_stem, syn_stem);
					log_info("+add stemmed synonym (TERM:%s, SYNONYM:%s)", org_stem.data(), syn_stem.data());
				}
#endif
			} else {
				// del
				if (syn_term.size() > 0) {
					// del synonym word
					syn_db->remove_synonym(org_term, syn_term);
					log_info("+remove synonym term (TERM:%s, SYNONYM:%s)", org_term.data(), syn_term.data());
#ifdef HAVE_SYNONYMS_STEM
					// stemmed
					if (org_stem.size() > 0) {
						syn_db->remove_synonym(org_stem, syn_stem);
						log_info("+remove stemmed synonym (TERM:%s, SYNONYM:%s)", org_stem.data(), syn_stem.data());
					}
#endif
				} else {
					// clear all synonyms
					syn_db->clear_synonyms(org_term);
					log_info("#clear synonym terms (TERM:%s)", org_term.data());
#ifdef HAVE_SYNONYMS_STEM
					// stemmed
					if (org_stem.size() > 0) {
						syn_db->clear_synonyms(org_stem);
						log_info("#clear stemmed synonyms (TERM:%s)", org_stem.data());
					}
#endif
				}
			}
			total_synonyms++;
		}
		goto doc_end;
	}

	// check the remove cmd
	if (cmd.cmd == CMD_INDEX_REMOVE && term != NULL) {
		if (rc == FETCH_SKIP) {
			log_info("~skip to remove document (ID:%s, SKIP_LEFT:%d)", term, num_skip - total - 1);
		} else if (bad_id) {
			log_notice("skip to remove document with invalid id");
		} else {
			rc = FETCH_DELETE;
			pending_values.erase(term); // pending values of a deleted document are meaningless
			stash_drop(term);
			if (archive_has(term)) {
				archive_remove(term);
				log_info("--remove the document from archive (ID:%s, ARCHIVE_DELETE:%d)", term, archive_delete);
			} else {
				total_delete++;
				database.delete_document(term);
				log_info("-remove the document (ID:%s, TOTAL_DELETE:%d)", term, total_delete);
			}
		}
		goto doc_end;
	}

	// other case, only CMD_INDEX_REQUEST was accepted
	if (cmd.cmd != CMD_INDEX_REQUEST) {
		goto doc_end;
	}

	only_values = (cmd.arg1 == CMD_INDEX_REQUEST_VALUES);
	if (rc != FETCH_SKIP) {
		if (cmd.arg1 == CMD_INDEX_REQUEST_FIELD) {
			field_dst = cmd.arg2;
			// the source vno follows the prefix of arg2 in `term' (buf & size have been reset above)
			field_src = -1;
			if (term != NULL && bufsize > 0) {
				char *end;
				const char *num;
				long v;

				vno_to_prefix(cmd.arg2, prefix);
				num = term + strlen(prefix);
				v = strtol(num, &end, 10);
				if (end == num || *end != '\0' || v < 0 || v >= XS_DATA_VNO) {
					field_dst = -1;	// invalid source, to be rejected
				} else {
					field_src = (int) v;
				}
			}
			only_values = has_id = false;
			rc = FETCH_FIELD;
		} else if (only_values) {
			if (term == NULL || bad_id) {
				log_notice("skip values request without valid document id");
				only_values = false;	// just consume the commands below
				rc = FETCH_SKIP;
			} else {
				rc = FETCH_VALUES;
			}
		} else if (bad_id) {
			log_notice("skip document request with invalid id");
			rc = FETCH_SKIP;
		} else {
			rc = (cmd.arg1 == CMD_INDEX_REQUEST_UPDATE && term != NULL) ? FETCH_UPDATE : FETCH_ADD;
		}
		if (has_id && (rc == FETCH_ADD || rc == FETCH_UPDATE || rc == FETCH_VALUES)) {
			req_idv = cmd.arg2;
		}
	}

	// create the document & wait a submit command
	indexer.set_document(doc);
	do {
		// read the doc cmd
		if (data_read(&cmd, sizeof(cmd)) < 0) {
			rc = FETCH_ABORT;
			goto doc_end;
		}

		// read buffer data assert(size == cmd.blen)
		size = XS_CMD_BUFSIZE(&cmd);
		if (size > 0) {
			if (size > lsize) {
				buf = (char *) realloc(buf, size + 1);
				if (buf == NULL) {
					rc = FETCH_ABORT;
					log_error("failed to allocate memory for doc command (CMD:%d, BUFSIZE:%d)", cmd.cmd, size);
					goto doc_end;
				}
				lsize = size;
			}
			if (data_read(buf, size) < 0) {
				rc = FETCH_ABORT;
				goto doc_end;
			}
			buf[size] = '\0';
		}

		// parse the cmd, assert(size==cmd.blen)?
		switch (cmd.cmd) {
			case CMD_INDEX_REQUEST:
			case CMD_INDEX_REMOVE:
			case CMD_INDEX_SYNONYMS:
				// another request before the submit of this one: the stream is broken, nothing of it is applied
				log_error("unexpected command inside a request, abort (CMD:%d)", cmd.cmd);
				rc = FETCH_ABORT;
				goto doc_end;
			case CMD_DOC_TERM:
				// arg1:wdf|flag, arg2:vno, blen:term_len, buf:term
				if (rc == FETCH_SKIP || rc == FETCH_VALUES || rc == FETCH_FIELD)
					break;
				// empty term cause to increase termpos
				if (size == 0) {
					indexer.increase_termpos();
				} else {
					string tt(buf, size);
					string pp;
					if (CMD_INDEX_VALUENO(cmd) != XS_DATA_VNO) {
						vno_to_prefix(CMD_INDEX_VALUENO(cmd), prefix);
						pp = string(prefix);
					}
					if (!CMD_INDEX_WITHPOS(cmd)) {
						doc.add_term(pp + tt, CMD_INDEX_WEIGHT(cmd));
					} else {
						// adding with position information
						doc.add_posting(pp + tt, indexer.get_termpos() + 1, CMD_INDEX_WEIGHT(cmd));
						indexer.increase_termpos(1);
					}
					// check stemmer
					if (CMD_INDEX_CHECK_STEM(cmd) && should_stem(tt)) {
						string ss("Z");
						ss += pp + stemmer(tt);
						doc.add_term(ss, CMD_INDEX_WEIGHT(cmd));
					}
				}
				break;
			case CMD_DOC_VALUE:
				// arg1:flag(numeric=0x80), arg2:vno, blen:content_len, buf:content
				if (rc == FETCH_FIELD) {
					break;
				}
				if (CMD_VALUE_KEEP(cmd) && rc != FETCH_SKIP && req_idv >= 0) {
					// the client declares a counter slot
					counters_add(CMD_INDEX_VALUENO(cmd), req_idv);
				}
				if (rc == FETCH_VALUES) {
					// arg1:flag(numeric=0x80,incr=0x40), collected here & merged into pending_values on submit
					if (CMD_INDEX_VALUENO(cmd) != XS_DATA_VNO) {
						if (CMD_VALUE_INCR(cmd)) {
							double delta = size > 0 ? strtod(buf, NULL) : 0;
							if (std::isfinite(delta)) {
								vops[CMD_INDEX_VALUENO(cmd)].incr += delta;
							}
						} else if (CMD_VALUE_NUMERIC(cmd) && size > 0 && !std::isfinite(strtod(buf, NULL))) {
							// not a finite number, ignored
						} else {
							value_op &op = vops[CMD_INDEX_VALUENO(cmd)];
							op.has_set = true;
							op.numeric = CMD_VALUE_NUMERIC(cmd) ? true : false;
							op.set = size > 0 ? string(buf, size) : string();
							op.incr = 0;
						}
					}
					break;
				}
				if (rc == FETCH_ADD || rc == FETCH_UPDATE) {
					seen[CMD_INDEX_VALUENO(cmd) & 0xff] = true;
					if (rc == FETCH_ADD && !has_id && has_source && size > 0 && size <= 200
							&& CMD_INDEX_VALUENO(cmd) == id_vno) {
						id_value.assign(buf, size);
					}
				}
				if (CMD_VALUE_KEEP(cmd) && CMD_INDEX_VALUENO(cmd) != XS_DATA_VNO
						&& (rc == FETCH_UPDATE || (rc == FETCH_ADD && has_source && has_id))) {
					// keep the old value, buf is the initial value for new document
					keeps[CMD_INDEX_VALUENO(cmd)] = size > 0 ? string(buf, size) : string();
					break;
				}
				if (rc != FETCH_SKIP && size > 0) {
					if (CMD_INDEX_VALUENO(cmd) == XS_DATA_VNO) {
						doc.set_data(buf);
					} else {
						if (!CMD_VALUE_NUMERIC(cmd)) {
							doc.add_value(CMD_INDEX_VALUENO(cmd), buf);
						} else {
							string enc = Xapian::sortable_serialise(strtod(buf, NULL));
							doc.add_value(CMD_INDEX_VALUENO(cmd), enc);
						}
					}
				}
				// save first value as ID term for logging
				if (term == NULL) {
					if (size > 0 && buf != NULL) {
						term = strdup(buf);
						if (term == NULL) {
							rc = FETCH_ABORT;
							log_error("failed to duplicate doc value for term (SIZE:%d)", size);
							goto doc_end;
						}
					} else {
						log_notice("skip empty first doc value for term");
					}
				}
				break;
			case CMD_DOC_INDEX:
				// arg1:weight|flag, arg2:vno, blen:content_len, buf:content
				// weight: 0~63, flag_64:withpos, flag_128:save value also
				seen[CMD_INDEX_VALUENO(cmd) & 0xff] = true;
				if (rc != FETCH_SKIP && rc != FETCH_VALUES && rc != FETCH_FIELD && size > 0) {
					// index text
					vno_to_prefix(CMD_INDEX_VALUENO(cmd), prefix);
					if (!CMD_INDEX_WITHPOS(cmd)) {
						indexer.index_text_without_positions(buf, CMD_INDEX_WEIGHT(cmd), prefix);
					} else {
						indexer.index_text(buf, CMD_INDEX_WEIGHT(cmd), prefix);
						indexer.increase_termpos();
					}
					// add value (numeric not supportted)
					if (CMD_INDEX_SAVE_VALUE(cmd)) {
						if (CMD_INDEX_VALUENO(cmd) == XS_DATA_VNO) {
							doc.set_data(buf);
						} else {
							doc.add_value(CMD_INDEX_VALUENO(cmd), buf);
						}
					}
				}
				break;
		}
	} while (cmd.cmd != CMD_INDEX_SUBMIT);

	// submit it
	if (rc == FETCH_ADD || rc == FETCH_UPDATE) {
		if (has_id) {
			idterm = term;
		} else if (!id_value.empty() && !counter_vnos.empty()) {
			// added without the id by a client which knows nothing about counters (rebuilding):
			// make the id term as the client indexes it
			vno_to_prefix(id_vno, prefix);
			idterm = prefix;
			for (size_t i = 0; i < id_value.size(); i++) {
				idterm += (char) tolower((unsigned char) id_value[i]);
			}
		}
		if (!idterm.empty() && (rc == FETCH_UPDATE || has_source)) {
			// registered counters not mentioned by the request at all are kept too
			for (std::set<int>::const_iterator cv = counter_vnos.begin(); cv != counter_vnos.end(); ++cv) {
				if (!seen[*cv]) {
					keeps.insert(std::make_pair(*cv, string()));
				}
			}
		}
	}
	if (rc == FETCH_ADD) {
		if (!keeps.empty()) {
			// rebuilding: kept values come from the live database, with the changes stashed before
			values_apply_term(idterm);
			values_keep(idterm, doc, keeps);
		} else if (!idterm.empty()) {
			stash_drop(idterm);
		}
		total_add++;
		database.add_document(doc);
		log_info("+add the document (ID:%s, TOTAL_ADD:%d)", term == NULL ? "NULL" : term, total_add);
	} else if (rc == FETCH_FIELD) {
		int num = field_op(field_dst, field_src);
		if (num < 0) {
			// not counted as processed, so it is run again (harmless) by next process
			log_notice("whole field operation interrupted, to be run again (DST:%d, SRC:%d)", field_dst, field_src);
			rc = FETCH_ABORT;
		} else {
			field_ops++;
			field_changed += num;
			log_notice("whole field operation (DST:%d, SRC:%d, DOCS:%d)", field_dst, field_src, num);
		}
	} else if (rc == FETCH_VALUES) {
		if (!vops.empty()) {
			value_ops &dst = pending_values[term];
			for (value_ops::const_iterator op = vops.begin(); op != vops.end(); ++op) {
				if (op->second.has_set) {
					dst[op->first] = op->second;
				} else {
					dst[op->first].incr += op->second.incr;
				}
			}
		}
		total_values++;
		log_info("=change values of the document (ID:%s, TOTAL_VALUES:%d)", term, total_values);
	} else if (rc == FETCH_UPDATE) {
		if (keeps.empty()) {
			// values submitted before a full update are replaced by it
			pending_values.erase(term);
			stash_drop(term);
		} else {
			// pending changes go to the old document first, then inherited by the new one
			values_apply_term(term);
			values_keep(term, doc, keeps);
		}
		if (archive_has(term)) {
			archive_remove(term);
			log_info("--remove the document from archive (ID:%s, ARCHIVE_DELETE:%d)", term, archive_delete);
		}
		total_update++;
		database.replace_document(term, doc);
		log_info("!update the document (ID:%s, TOTAL_UPDATE:%d)", term == NULL ? "NULL" : term, total_update);
	} else {
		log_info("~skip to update/add the document (ID:%s, SKIP_LEFT:%d)",
				term == NULL ? "NULL" : term, num_skip - total - 1);
	}
	__TRY_FETCH_END__;

doc_end:
	if (buf != NULL) free(buf);
	if (term != NULL) free(term);

	return rc;
}

/**
 * Main function(entrance)
 * @param argc
 * @param argv
 */
int main(int argc, char *argv[])
{
	int num_commit, num_limit, multi, size_limit;
	time_t t_begin;
	char *db_path, *fpath;
	struct xs_import_hdr hdr;

	// init variables
	db_path = fpath = NULL;
	flag = FLAG_TRANSACTION;
	num_limit = bytes_read = 0;
	num_skip = -1;
	size_limit = DEFAULT_COMMIT_SIZE * 1048576;
	num_commit = DEFAULT_COMMIT_NUMBER;
	multi = DEFAULT_SCWS_MULTI;
	stemmer = Xapian::Stem(DEFAULT_STEMMER);

	// open logger
	log_open("stderr", "import", -1);

	// parse the arguments
	if ((prog_name = strrchr(argv[0], '/')) != NULL) prog_name++;
	else prog_name = argv[0];

	while ((fd = getopt(argc, argv, "vhHNQSVd:f:k:l:m:n:s:t:z:")) != -1) {
		switch (fd) {
			case 'H': flag |= FLAG_HEADER_ONLY;
				break;
			case 'N': flag &= ~FLAG_TRANSACTION;
				break;
			case 'S': flag |= FLAG_CORRECTION;
				break;
			case 'Q': log_level(LOG_ERR);
				break;
			case 'V': log_level(LOG_INFO);
				break;
			case 'd': db_path = optarg;
				break;
			case 'f': fpath = optarg;
				break;
			case 'k': num_skip = atoi(optarg);
				break;
			case 'l': num_limit = atoi(optarg);
				break;
			case 'm': multi = atoi(optarg) & 0x0f;
				break;
			case 'n':
				num_commit = atoi(optarg);
				if (num_commit <= 0)
					num_commit = DEFAULT_COMMIT_NUMBER;
				break;
			case 't':
				try {
					stemmer = Xapian::Stem(optarg);
				} catch (...) {
					log_error("invalid stemmer language (LANG:%s)", optarg);
					goto main_end;
				}
				break;
			case 's':
			{
				FILE *fp = fopen(optarg, "r");
				if (fp == NULL) {
					log_notice("stopwords file not found (FILE:%s)", optarg);
				} else {
					char buf[64], *ptr;
					buf[sizeof(buf) - 1] = '\0';
					while (fgets(buf, sizeof(buf) - 1, fp) != NULL) {
						if (buf[0] == ';' || buf[0] == '#' || buf[0] == '\r' || buf[0] == '\n')
							continue;
						ptr = buf + strlen(buf) - 1;
						while (ptr > buf && (*ptr == ' ' || *ptr == '\t' || *ptr == '\r' || *ptr == '\n')) ptr--;
						ptr[1] = '\0';
						ptr = buf;
						if (*ptr == '\0') continue;
						while (*ptr == ' ' || *ptr == '\t') ptr++;
						stopper.add(ptr);
						log_info("stopword added (WORD:%s)", ptr);
					}
					fclose(fp);
				}
			}
				break;
			case 'z':
				size_limit = atoi(optarg);
				if (size_limit < 0 && size_limit > 1024)
					size_limit = DEFAULT_COMMIT_SIZE;
				size_limit <<= 20;
				break;
			case 'v':
				show_version();
				break;
			case 'h':
				show_usage();
				break;
			case '?':
			default:
				log_error("Use `-h' option to get more help messages");
				goto main_end;
		}
	}

	// other arguments [db] [file]
	argc -= optind;
	if (argc > 0 && db_path == NULL) {
		db_path = argv[optind++];
		argc--;
	}
	if (argc > 0 && fpath == NULL) {
		fpath = argv[optind++];
		argc--;
	}

	// check and open the database
	if (db_path == NULL && !(flag & FLAG_HEADER_ONLY)) {
		log_error("you should specify the database using `-d' option");
		goto main_end;
	}
	// check the input file(failed? redirect to <STDIN>
	if (fpath == NULL) {
		log_notice("read from STDIN, you may specify the input file using `-f' option");
		fd = STDIN_FILENO;
		flag |= FLAG_STDIN;
	} else if ((fd = open(fpath, O_RDWR)) < 0 || !FLOCK_WR_NB(fd)) {
		log_error("failed to open/lock the input file (FILE:%s, ERROR:%s)", fpath, strerror(errno));
		flag |= FLAG_TERMINATED;
		goto main_end;
	}

	// set the env: XAPIAN_FLUSH_THRESHOLD=10000
	if (num_commit != 10000) {
		char envbuf[64];
		sprintf(envbuf, "XAPIAN_FLUSH_THRESHOLD=%d", num_commit);
		putenv(envbuf);
	}

	// install basic signal handler
	pcntl_base_signal();

	// read header
	if (header_read(&hdr) < 0) {
		log_error("faiiled to read import file header");
		flag |= FLAG_TERMINATED;
		goto main_end;
	}

	// just show file header
	if (flag & FLAG_HEADER_ONLY) {
		printf("Import file header of `%s': ", fpath == NULL ? "<STDIN>" : fpath);
		if (flag & FLAG_STDIN) {
			printf("** Not supported **\n");
		} else if (flag & FLAG_HEADER) {
			printf("{ proc_num:%d, eff_size:%lld, ... }\n", hdr.proc_num, hdr.eff_size);
		} else {
			printf("** Not Found **\n");
		}
		goto main_end;
	}

	// reset num_skip & filesize
	if (num_skip < 0) {
		num_skip = (flag & FLAG_HEADER) ? hdr.proc_num : 0;
		skip_auto = true;
	}
	if (flag & FLAG_HEADER) {
		struct stat st;
		if (!fstat(fd, &st) && st.st_size > hdr.eff_size) {
			ftruncate(fd, hdr.eff_size);
			log_notice("reset file size (ST_SIZE:%lld, EFF_SIZE:%lld)", st.st_size, hdr.eff_size);
		}
		// token to identify this file, for the position saved in database
		if (hdr.reserved[0] == '\0') {
			char tok[20];
			snprintf(tok, sizeof(tok), "%08x%08x", (unsigned int) time(NULL), (unsigned int) getpid() ^ ((unsigned int) rand() << 16));
			if (pwrite(fd, tok, 16, sizeof(XS_CMD) + offsetof(struct xs_import_hdr, reserved)) == 16) {
				fdatasync(fd);
				memcpy(hdr.reserved, tok, 16);
			}
		}
		resume_token.assign(hdr.reserved, strnlen(hdr.reserved, 16));
	}

	// try open the database
	total = total_add = total_update = total_delete = 0;
	try {
		char *ptr;
		if ((ptr = strchr(db_path, ':')) == NULL) {
			database = Xapian::WritableDatabase(db_path, Xapian::DB_CREATE_OR_OPEN);
		} else {
			*ptr++ = '\0';
			database = Xapian::Remote::open_writable(db_path, atoi(ptr), 5000, 1000);
		}

		indexer.set_stemmer(stemmer);
		indexer.set_stopper(&stopper);
		indexer.set_database(database);
		indexer.set_scws(load_user_scws(multi, db_path));

		if (flag & FLAG_CORRECTION) {
			indexer.set_flags(Xapian::TermGenerator::FLAG_SPELLING);
		}

	} catch (const Xapian::Error &e) {
		log_error("xapian exception (ERROR:%s)", e.get_msg().data());
		flag |= FLAG_TERMINATED;
		goto main_end;
	} catch (...) {
		log_error("failed to initialize the database and indexer (DB:%s)", db_path);
		flag |= FLAG_TERMINATED;
		goto main_end;
	}

	// rebuilding database (xxx.re): open the live one as the source of kept values
	{
		size_t len = strlen(db_path);
		if (len > 3 && !strcmp(db_path + len - 3, ".re")) {
			string live(db_path, len - 3);
			try {
				source_db = Xapian::Database(live);
				has_source = true;
				counters_parse(source_db.get_metadata(COUNTERS_KEY));
			} catch (...) {
			}
			size_t pos = live.rfind('/');
			if (!strcasecmp(live.c_str() + (pos == string::npos ? 0 : pos + 1), DEFAULT_DB_NAME)) {
				try {
					Xapian::Database live_a(live + "_a");
					counters_parse(live_a.get_metadata(COUNTERS_KEY));
					source_db.add_database(live_a);
					has_source = true;
				} catch (...) {
				}
			}
			log_info("rebuilding database, source for kept values %s (DB:%s)", has_source ? "opened" : "not found", live.c_str());
		}
	}

	// try to open the archive database
	syn_db = &database;
	archive_delete = 0;
	try {
		char *ptr = strrchr(db_path, '/');
		if (ptr == NULL) {
			ptr = db_path;
		} else {
			ptr++;
		}
		if (!strcasecmp(ptr, DEFAULT_DB_NAME)) {
			char dba_path[256];

			flag |= FLAG_DEFAULT_DB;
			snprintf(dba_path, sizeof(dba_path), "%.*s" DEFAULT_DB_NAME "_a", (int) (ptr - db_path), db_path);

			log_info("try to open archive database (DB_A:%s)", dba_path);
			archive_missing = access(dba_path, F_OK) != 0;
			archive = Xapian::WritableDatabase(dba_path, Xapian::DB_OPEN);
			syn_db = &archive;
			flag |= FLAG_ARCHIVE;
			log_info("open archive database sucessfully");
		}
	} catch (...) {
		log_info("failed to open archive database");
	}

	// recover the archive journal left by a crashed process, drop stashed changes of finished rebuilding
	try {
		string saved = database.get_metadata(AJOURNAL_KEY);
		bool dirty = false;
		if (!saved.empty()) {
			// loaded first, so that it is kept (and compacting is refused) if anything fails below
			ajournal_unpack(saved, ajournal);
			ajournal_saved = ajournal;
			if (flag & FLAG_ARCHIVE) {
				archive_journal failed;
				int num = (int) ajournal.size();

				ajournal_apply(ajournal, failed);
				database.set_metadata(AJOURNAL_KEY, failed.empty() ? string() : ajournal_pack(failed));
				database.commit();
				ajournal.swap(failed);
				ajournal_saved = ajournal;
				log_alert("archive journal recovered (ENTRIES:%d, FAILED:%d)", num, (int) ajournal.size());
			} else if (archive_missing) {
				// there is not archive any more, so is everything the journal is about
				log_error("archive database not found, drop its journal (ENTRIES:%d)", (int) ajournal.size());
				ajournal.clear();
				ajournal_saved.clear();
				database.set_metadata(AJOURNAL_KEY, string());
				dirty = true;
			} else {
				log_error("archive database can not be opened, keep its journal (ENTRIES:%d)", (int) ajournal.size());
			}
		}
		if (dirty) {
			database.commit();
		}
	} catch (const Xapian::Error &e) {
		log_error("xapian exception on recovering archive journal (ERROR:%s)", e.get_msg().data());
	}
	try {
		bool dirty = false;
		// counter slots known by the server (the archive holds a copy across compacting)
		{
			string mine = database.get_metadata(COUNTERS_KEY);
			counters_parse(mine);
			if (flag & FLAG_ARCHIVE) {
				counters_parse(archive.get_metadata(COUNTERS_KEY));
			}
			if (!counter_vnos.empty() && counters_pack() != mine) {
				counters_dirty = true;
			}
		}
		// position saved together with the data, it is never behind the one in file header
		if (skip_auto && !resume_token.empty()) {
			string pos = database.get_metadata(RESUME_KEY);
			size_t len = resume_token.size();
			if (pos.size() > len + 1 && pos[len] == ':' && !pos.compare(0, len, resume_token)) {
				int done = atoi(pos.c_str() + len + 1);
				if (done > num_skip) {
					log_notice("use the position saved in database (HEADER:%d, SAVED:%d)", num_skip, done);
					num_skip = done;
				}
			}
		}
		std::vector<string> keys;
		for (Xapian::TermIterator ti = database.metadata_keys_begin(STASH_PREFIX); ti != database.metadata_keys_end(STASH_PREFIX); ++ti) {
			keys.push_back(*ti);
			if (has_source) break;
		}
		if (has_source) {
			has_stash = !keys.empty();
		} else if (!keys.empty()) {
			for (size_t i = 0; i < keys.size(); i++) {
				database.set_metadata(keys[i], string());
			}
			dirty = true;
			log_notice("drop stashed values of documents not rebuilt (NUM:%d)", (int) keys.size());
		}
		if (dirty) {
			database.commit();
		}
	} catch (const Xapian::Error &e) {
		log_error("xapian exception on recovering (ERROR:%s)", e.get_msg().data());
	}

	// read the file & count them
	batch_limit = num_commit;
	t_begin = time(NULL);
	log_notice("begin to import (NUM_BATCH:%d, NUM_LIMIT:%d, SIZE_LIMIT:%dMB, TOTAL:%d, SKIP:%d)",
			num_commit, num_limit, size_limit >> 20, database.get_doccount(), num_skip);

	if (flag & FLAG_TRANSACTION) {
		database.begin_transaction();
	}
	while (!(flag & FLAG_TERMINATED) && ((argc = doc_fetch()) != FETCH_ABORT)) {
		if (argc != FETCH_DIRTY) {
			total++;
			if (argc != FETCH_VALUES) {
				batch_docs++;
			}
		}
		if (num_limit > 0 && (total - num_skip) == num_limit) {
			log_notice("number of import documents reach the upper limit (LIMIT:%d)", num_limit);
			break;
		} else if (total > 0 && ((batch_docs + (int) pending_values.size()) >= num_commit || bytes_read > size_limit)) {
			if (total > num_skip) {
				batch_committed(1);
			}

			argc = time(NULL) - t_begin;
			log_notice("%s progress (PROC_TOTAL:%d, NUM_BATCH:%d, SIZE_READ:%.2fMB, TIME:%d'%02d\")",
					total > num_skip ? "committed" : "skipped", total, num_commit,
					(double) bytes_read / 1048576, argc / 60, argc % 60);
			bytes_read = 0;
			batch_docs = 0;
		}
	}

	// last committed
	batch_committed(0);
	if ((flag & FLAG_HEADER) && !commit_failed) {
		// the position in file header must be safe before the main database is replaced by compacting
		fdatasync(fd);
	}

	// finished report
	argc = time(NULL) - t_begin;
	log_alert("%s (ADD:%d, UPDATE:%d, DELETE:%d[%d], SYNONYMS:%d, VALUES:%d[DOCS:%d,MISSING:%d], FIELD:%d[%d], PROC_TOTAL:%d, DB_TOTAL:%d, TIME:%d'%02d\")",
			(flag & FLAG_TERMINATED ? "aborted" : "finished"),
			total_add, total_update, total_delete, archive_delete, total_synonyms,
			total_values, values_applied, values_missing, field_ops, field_changed, total,
			database.get_doccount(), argc / 60, argc % 60);

	// check to archive
	// NOTE: compacting renumbers the documents of archive, never do it with unapplied journal (some entries are keyed by docid)
	if (!ajournal.empty()) {
		log_error("archive journal is not applied, skip compacting (ENTRIES:%d)", (int) ajournal.size());
	}
	if ((flag & FLAG_DEFAULT_DB) && !(flag & FLAG_TERMINATED) && ajournal.empty()
			&& (database.get_doccount() >= DEFAULT_ARCHIVE_THRESHOLD)) {
		char *ptr = strrchr(db_path, '/');
		int arc_ok = 0;

		log_alert("compact the database into archive (DB:%s, TOTAL:%d)", db_path, database.get_doccount());
		// the new archive takes the metadata of the old one first, make sure it knows all counters
		// NOTE: must be done before changing the working directory (the archive is opened by relative path)
		if ((flag & FLAG_ARCHIVE) && !counter_vnos.empty()) {
			try {
				if (archive.get_metadata(COUNTERS_KEY) != counters_pack()) {
					archive.set_metadata(COUNTERS_KEY, counters_pack());
					archive.commit();
				}
			} catch (const Xapian::Error &e) {
				log_error("failed to save counters into archive (ERROR:%s)", e.get_msg().data());
			}
		}
		if (ptr != NULL) {
			ptr[1] = '\0';
			chdir(db_path);
		}

		database.close();

		// if db_a is missing but db_o exists (previous failed archive), restore it
		// NOTE: this check must happen BEFORE FLAG_ARCHIVE test, because FLAG_ARCHIVE
		// is only set when db_a was successfully opened at startup. In the exact
		// failure scenario we're recovering from (db_a lost, only db_o remains),
		// FLAG_ARCHIVE would be false.
		if (!(flag & FLAG_ARCHIVE)
				&& access(DEFAULT_DB_NAME "_a", R_OK) != 0
				&& access(DEFAULT_DB_NAME "_o", R_OK) == 0) {
			log_notice("db_a missing but db_o found, restoring from previous backup");
			if (system("/bin/mv -f " DEFAULT_DB_NAME "_o " DEFAULT_DB_NAME "_a") != 0) {
				log_error("failed to restore db_o -> db_a, abort archive");
				goto arc_end;
			}
			// re-open restored archive and set flag so compact path is taken
			try {
				archive = Xapian::WritableDatabase(DEFAULT_DB_NAME "_a", Xapian::DB_OPEN);
				flag |= FLAG_ARCHIVE;
				log_notice("restored archive database opened successfully");
			} catch (const Xapian::Error &e) {
				// db_a was just restored from db_o and is the last recoverable copy.
				// Do NOT continue with archive flow — leave db_a for manual recovery.
				log_error("failed to open restored archive (ERROR:%s), abort to preserve db_a",
						e.get_msg().data());
				goto arc_end;
			}
		}

		if (flag & FLAG_ARCHIVE) {
			archive.close();

			// 1. clean stale intermediate db_c from previous failed attempts
			// NOTE: keep db_o as recovery fallback until compact succeeds
			log_info("rm -rf db_c");
			system("/bin/rm -rf " DEFAULT_DB_NAME "_c");

			// 2. merge: db_a + db -> db_c
			log_info("xapian-compact db_a + db = db_c");
			if (system(XAPIAN_DIR "/bin/xapian-compact -n " DEFAULT_DB_NAME "_a " DEFAULT_DB_NAME " " DEFAULT_DB_NAME "_c") != 0) {
				log_error("xapian-compact failed, abort archive");
				goto arc_end;
			}

			// 4. rotate: compact succeeded (db_c is safe), now clear old db_o and rotate
			log_info("rm -rf db_o");
			system("/bin/rm -rf " DEFAULT_DB_NAME "_o");
			log_info("mv -f db_a db_o");
			if (system("/bin/mv -f " DEFAULT_DB_NAME "_a " DEFAULT_DB_NAME "_o") != 0) {
				log_error("failed to move db_a to db_o, abort archive");
				goto arc_end;
			}

			// 5. promote: db_c -> db_a (new archive in place)
			log_info("mv -f db_c db_a");
			if (system("/bin/mv -f " DEFAULT_DB_NAME "_c " DEFAULT_DB_NAME "_a") != 0) {
				log_error("failed to move db_c to db_a, attempt rollback db_o -> db_a");
				if (system("/bin/mv -f " DEFAULT_DB_NAME "_o " DEFAULT_DB_NAME "_a") != 0) {
					log_error("rollback also failed, db_a missing! manual recovery needed from db_o");
				}
				goto arc_end;
			}

			// 6. remove old db (its data is now merged into db_a)
			log_info("rm -rf db");
			if (system("/bin/rm -rf " DEFAULT_DB_NAME) != 0) {
				log_error("failed to remove old db after archive, search may return duplicates");
			}
			arc_ok = 1;
		} else {
			// no existing archive: just rename db -> db_a
			log_info("mv -f db db_a");
			if (system("/bin/mv -f " DEFAULT_DB_NAME " " DEFAULT_DB_NAME "_a") != 0) {
				log_error("failed to move db to db_a, abort archive");
				goto arc_end;
			}
			arc_ok = 1;
		}

arc_end:
		if (arc_ok) {
			// re-create empty db with retry for transient lock conflicts
			// (searchd workers may briefly hold read locks on the db path during reopen)
			int retry;
			for (retry = 0; retry < 3; retry++) {
				try {
					log_info("re-create the empty default db (ATTEMPT:%d/3)", retry + 1);
					if (retry > 0) {
						sleep(1);
					}
					database = Xapian::WritableDatabase(DEFAULT_DB_NAME, Xapian::DB_CREATE_OR_OPEN);
					break;
				} catch (const Xapian::DatabaseLockError &e) {
					log_error("lock conflict creating empty db (ATTEMPT:%d/3, ERROR:%s)",
							retry + 1, e.get_msg().data());
				} catch (const Xapian::Error &e) {
					log_error("failed to re-create empty db (ATTEMPT:%d/3, ERROR:%s)",
							retry + 1, e.get_msg().data());
					break; // non-lock errors: no point retrying
				}
			}
			if (retry >= 3) {
				log_error("CRITICAL: empty db creation failed after 3 attempts, "
						"archive data is safe in db_a, db will be re-created on next import");
				// NOTE: do NOT set FLAG_TERMINATED here. Archive already succeeded and
				// data is safe in db_a. A non-zero exit would cause indexd to keep the
				// .snd file for retry, leading to duplicate data import.
			}
		} else {
			// archive is an optimization, does not affect imported data (already in db)
			// do not set FLAG_TERMINATED: import itself succeeded, only archive failed
			log_error("archive aborted, database left as-is to avoid data loss");
		}
	}
	database.close();

main_end:
	if (fd >= 0) {
		if (!(flag & FLAG_STDIN)) {
			FLOCK_UN(fd);
		}
		close(fd);
	}
	log_close();
	exit((flag & FLAG_TERMINATED) ? -1 : 0);
}
