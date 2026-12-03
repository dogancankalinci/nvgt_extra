/* nvgt_sqlite.cpp - sqlite plugin code
 *
 * NVGT - NonVisual Gaming Toolkit
 * Copyright (c) 2022-2025 Sam Tupy
 * https://nvgt.dev
 * This software is provided "as-is", without any express or implied warranty. In no event will the authors be held liable for any damages arising from the use of this software.
 * Permission is granted to anyone to use this software for any purpose, including commercial applications, and to alter it and redistribute it freely, subject to the following restrictions:
 * 1. The origin of this software must not be misrepresented; you must not claim that you wrote the original software. If you use this software in a product, an acknowledgment in the product documentation would be appreciated but is not required.
 * 2. Altered source versions must be plainly marked as such, and must not be misrepresented as being the original software.
 * 3. This notice may not be removed or altered from any source distribution.
*/

#include <exception>
#include "nvgt_sqlite.h"
#include "pack.h"
// Before this became a plugin it used to support obfuscation of angelscript function signatures, replace the below macro to reenable that.
#define _O(s) s
static asIScriptEngine* g_ScriptEngine = NULL;

std::string stdstr(const char* val, size_t s = 0) {
	if (!val) return "";
	if (s)
		return std::string(val, s);
	return std::string(val);
}

static bool sqlite_started = false;
void init_sqlite() {
	if (sqlite_started) return;
	sqlite3_auto_extension((void(*)(void))sqlite3_eval_init);
	sqlite3_auto_extension((void(*)(void))sqlite3_spellfix_init);
	sqlite_started = true;
}

// A call into sqlite that can run the authorizer, a script function, on this thread: preparing a statement, sqlite3_exec() (which prepares
// each of its statements) and a step (which prepares its statement again when it has expired or its schema changed). The innermost is
// first. sqlite goes on using the connection once the authorizer returns, which can close() the database or let go of the last reference
// to it: sqlite3_close_v2() then freed the connection under sqlite3_prepare_v2() (nothing holds a connection whose first statement is
// still being prepared), which went on with it. The connection is now closed once the outermost of these calls using it on this thread has
// returned. A C++ exception thrown in a callback (std::bad_alloc copying a string) went on through sqlite's own code, written in C,
// which has no clean up for it: the connection was left locked by this thread with the statement half prepared (and leaked once closed),
// or the call ended in std::terminate() where that code has no unwind information. The callback keeps it here and returns a failure, and
// the call throws it once sqlite has returned.
struct sqlite_call;
static thread_local sqlite_call* t_sqlite_calls = nullptr;
struct sqlite_call {
	sqlite3* conn;
	sqlite3DB* owner; // Held for the call (the authorizer can let go of it), null for a statement's step.
	sqlite_call* outer;
	bool close_after;
	std::exception_ptr error;
	sqlite_call(sqlite3* c, sqlite3DB* o) : conn(c), owner(o), outer(t_sqlite_calls), close_after(false) {
		if (owner) owner->add_ref();
		t_sqlite_calls = this;
	}
	~sqlite_call() {
		t_sqlite_calls = outer;
		if (close_after) sqlite3_close_v2(conn);
		if (owner) owner->release();
	}
	void throw_error() {
		if (error) std::rethrow_exception(error);
	}
	sqlite_call(const sqlite_call&) = delete;
	sqlite_call& operator=(const sqlite_call&) = delete;
};
// Called from a callback's catch block, see sqlite_call.
static void sqlite_callback_failed() {
	if (t_sqlite_calls && !t_sqlite_calls->error) t_sqlite_calls->error = std::current_exception();
}
// Closes a connection, or has the outermost call using it on this thread close it once it returns, see sqlite_call.
static int sqlite_close_connection(sqlite3* conn) {
	sqlite_call* user = nullptr;
	for (sqlite_call* c = t_sqlite_calls; c; c = c->outer) {
		if (c->conn == conn) user = c;
	}
	if (!user) return sqlite3_close_v2(conn);
	user->close_after = true;
	return SQLITE_OK; // What sqlite3_close_v2() returns for an open connection.
}

sqlite3statement::sqlite3statement(sqlite3_stmt* s) : statement(s), ref_count(1) {}
void sqlite3statement::add_ref() {
	asAtomicInc(ref_count);
}
void sqlite3statement::release() {
	if (asAtomicDec(ref_count) < 1) {
		sqlite3_finalize(statement);
		delete this;
	}
}
int sqlite3statement::step() {
	// Held for the step, which can run the authorizer (see sqlite_call): letting go of the last reference to the statement there finalized
	// it under sqlite3_step().
	struct statement_hold {
		sqlite3statement* s;
		~statement_hold() { s->release(); }
	} hold{this};
	add_ref();
	sqlite_call call(sqlite3_db_handle(statement), nullptr);
	int ret = sqlite3_step(statement);
	call.throw_error();
	return ret;
}
int sqlite3statement::reset() { return sqlite3_reset(statement); }
std::string sqlite3statement::get_expanded_sql_statement() { return stdstr(sqlite3_expanded_sql(statement)); }
std::string sqlite3statement::get_sql_statement() { return stdstr(sqlite3_sql(statement)); }
int sqlite3statement::get_column_count() { return sqlite3_column_count(statement); }
int sqlite3statement::get_bind_param_count() { return sqlite3_bind_parameter_count(statement); }
// A value is always bound as a copy (SQLITE_TRANSIENT), whatever transient says: with SQLITE_STATIC sqlite kept the address of the
// script's string, which a temporary (an expression, a number or a literal converted to a string) or a later change to the variable
// freed before the statement ran, and the statement read freed memory. A string left as it was until the statement ran gives the same
// result either way. The size is passed whole: past 2^31 bytes it was cut to an int (bind_text then read only up to the first null
// byte, or bound part of the string), and sqlite now refuses such a value (SQLITE_TOOBIG) as too long.
int sqlite3statement::bind_blob(int index, const std::string& val, bool transient) { return sqlite3_bind_blob64(statement, index, val.data(), val.size(), SQLITE_TRANSIENT); }
int sqlite3statement::bind_double(int index, double val) { return sqlite3_bind_double(statement, index, val); }
int sqlite3statement::bind_int(int index, int val) { return sqlite3_bind_int(statement, index, val); }
int sqlite3statement::bind_int64(int index, asINT64 val) { return sqlite3_bind_int64(statement, index, val); }
int sqlite3statement::bind_null(int index) { return sqlite3_bind_null(statement, index); }
int sqlite3statement::bind_param_index(const std::string& name) { return sqlite3_bind_parameter_index(statement, name.c_str()); }
std::string sqlite3statement::bind_param_name(int index) { return stdstr(sqlite3_bind_parameter_name(statement, index)); }
int sqlite3statement::bind_text(int index, const std::string& val, bool transient) { return sqlite3_bind_text64(statement, index, val.data(), val.size(), SQLITE_TRANSIENT, SQLITE_UTF8); } // See bind_blob.
int sqlite3statement::clear_bindings() { return sqlite3_clear_bindings(statement); }
std::string sqlite3statement::column_blob(int index) { return stdstr((const char*)sqlite3_column_blob(statement, index), column_bytes(index)); }
int sqlite3statement::column_bytes(int index) { return sqlite3_column_bytes(statement, index); }
std::string sqlite3statement::column_decltype(int index) { return stdstr(sqlite3_column_decltype(statement, index)); }
double sqlite3statement::column_double(int index) { return sqlite3_column_double(statement, index); }
int sqlite3statement::column_int(int index) { return sqlite3_column_int(statement, index); }
asINT64 sqlite3statement::column_int64(int index) { return sqlite3_column_int64(statement, index); }
std::string sqlite3statement::column_name(int index) { return stdstr(sqlite3_column_name(statement, index)); }
int sqlite3statement::column_type(int index) { return sqlite3_column_type(statement, index); }
std::string sqlite3statement::column_text(int index) { return stdstr((const char*)sqlite3_column_text(statement, index), column_bytes(index)); }

sqlite3context::sqlite3context(sqlite3_context* ctx) : ref_count(1), c(ctx) {}
void sqlite3context::add_ref() {
	asAtomicInc(ref_count);
}
void sqlite3context::release() {
	if (asAtomicDec(ref_count) < 1)
		delete this;
}
// Copied, as a bound value is, see sqlite3statement::bind_blob.
void sqlite3context::set_blob(const std::string& val, bool transient) { sqlite3_result_blob64(c, val.data(), val.size(), SQLITE_TRANSIENT); }
void sqlite3context::set_double(double val) { sqlite3_result_double(c, val); }
void sqlite3context::set_error(const std::string& errormsg, int errorcode) { sqlite3_result_error(c, errormsg.c_str(), errormsg.size()); sqlite3_result_error_code(c, errorcode); }
void sqlite3context::set_int(int val) { sqlite3_result_int(c, val); }
void sqlite3context::set_int64(asINT64 val) { sqlite3_result_int64(c, val); }
void sqlite3context::set_null() { sqlite3_result_null(c); }
void sqlite3context::set_text(const std::string& val, bool transient) { sqlite3_result_text64(c, val.data(), val.size(), SQLITE_TRANSIENT, SQLITE_UTF8); }

sqlite3value::sqlite3value(sqlite3_value* val) : ref_count(1), v(val) {}
void sqlite3value::add_ref() {
	asAtomicInc(ref_count);
}
void sqlite3value::release() {
	if (asAtomicDec(ref_count) < 1)
		delete this;
}
std::string sqlite3value::get_blob() { return stdstr((const char*)sqlite3_value_blob(v), get_bytes()); }
int sqlite3value::get_bytes() { return sqlite3_value_bytes(v); }
double sqlite3value::get_double() { return sqlite3_value_double(v); }
int sqlite3value::get_int() { return sqlite3_value_int(v); }
asINT64 sqlite3value::get_int64() { return sqlite3_value_int64(v); }
int sqlite3value::get_type() { return sqlite3_value_type(v); }
std::string sqlite3value::get_text() { return stdstr((const char*)sqlite3_value_text(v), get_bytes()); }




// The authorizer is given the database object's link rather than the object, which can be freed while sqlite still calls the authorizer:
// let go of in the authorizer of a statement's step (which doesn't hold the object, only the statement), the object is freed but its
// connection is closed only once that step has returned (see sqlite_call), and the rest of the statement's preparation calls the
// authorizer again. Once the object is gone the link reads as a database with no authorizer, as a closed one does.
int sqlite_authorizer_callback(void* user_data, int action, const char* extra1, const char* extra2, const char* extra3, const char* extra4) {
	sqlite3DB* db = ((sqlite3db_link*)user_data)->owner;
	if (!db || !db->authorizer) return SQLITE_ABORT;
	asIScriptContext* ctx = g_ScriptEngine->RequestContext();
	if (!ctx) return SQLITE_ABORT;
	int ret = SQLITE_ABORT;
	try { // See sqlite_call.
		if (ctx->Prepare(db->authorizer) >= 0) {
			std::string x1 = (extra1 ? extra1 : ""), x2 = (extra2 ? extra2 : ""), x3 = (extra3 ? extra3 : ""), x4 = (extra4 ? extra4 : "");
			ctx->SetArgObject(0, &db->authorizer_user_data);
			ctx->SetArgDWord(1, action);
			ctx->SetArgObject(2, &x1);
			ctx->SetArgObject(3, &x2);
			ctx->SetArgObject(4, &x3);
			ctx->SetArgObject(5, &x4);
			if (ctx->Execute() == asEXECUTION_FINISHED)
				ret = ctx->GetReturnDWord();
		}
	} catch (...) {
		sqlite_callback_failed();
		ret = SQLITE_ABORT;
	}
	g_ScriptEngine->ReturnContext(ctx);
	return ret;
}
int sqlite3exec_callback(void* user, int colc, char** colvs, char** colns) {
	if (!user) return SQLITE_OK;
	try { // See sqlite_call.
		CScriptArray* parent_array = (CScriptArray*)user;
		asUINT row = parent_array->GetSize();
		// A row the array couldn't take (Resize() raised the exception, out of memory) is left out: the last element was taken as its row
		// and overwritten with it, or, for an empty array, the null that At() gave for it was written through; also for a row whose
		// columns couldn't be made.
		parent_array->Resize(row + 1);
		if (parent_array->GetSize() != row + 1) return SQLITE_OK;
		CScriptArray* array = (CScriptArray*)parent_array->At(row);
		if (!array) return SQLITE_OK;
		array->Resize(colc);
		if (array->GetSize() != asUINT(colc)) return SQLITE_OK;
		for (int i = 0; i < colc; i++)
			((std::string*)(array->At(i)))->assign(stdstr(colvs[i]));
	} catch (...) {
		sqlite_callback_failed();
		return 1; // sqlite3_exec() stops with SQLITE_ABORT.
	}
	return SQLITE_OK;
}
typedef struct {
	asIScriptFunction* func;
	std::string userdata;
} sqlite3func;
void sqlite3func_callback(sqlite3_context* sctx, int argc, sqlite3_value** argv) {
	sqlite3func* f = (sqlite3func*)sqlite3_user_data(sctx);
	asIScriptContext* ctx = g_ScriptEngine->RequestContext();
	if (!ctx) {
		sqlite3_result_error(sctx, "Unable to acquire angelscript context", -1);
		return;
	}
	// The context is given back on both paths: it was never given back, and each call kept one (with a reference to the engine) for good.
	if (ctx->Prepare(f->func) < 0) {
		g_ScriptEngine->ReturnContext(ctx);
		sqlite3_result_error(sctx, "Unable to prepare angelscript function", -1);
		return;
	}
	g_ScriptEngine->ReturnContext(ctx);
}


sqlite3DB::sqlite3DB() : db(NULL), authorizer(NULL), ref_count(1), link(std::make_shared<sqlite3db_link>()) {
	link->owner = this;
	init_sqlite();
}
sqlite3DB::sqlite3DB(const std::string& filename, int mode) : db(NULL), authorizer(NULL), ref_count(1), link(std::make_shared<sqlite3db_link>()) {
	link->owner = this;
	open(filename, mode);
}
void sqlite3DB::add_ref() {
	asAtomicInc(ref_count);
}
void sqlite3DB::release() {
	if (asAtomicDec(ref_count) < 1) {
		link->owner = nullptr; // See sqlite_authorizer_callback.
		if (db) sqlite_close_connection(db);
		if (authorizer) authorizer->Release();
		delete this;
	}
}
int sqlite3DB::close() {
	int ret = -1;
	// Taken out before it is let go of: its destructor (a delegate's object) can call close() again, which let go of it a second time.
	if (asIScriptFunction* auth = authorizer) {
		authorizer = NULL;
		auth->Release();
	}
	if (db) {
		// Closed with sqlite3_close_v2(), as release() closes it: with a statement still alive (a sqlite3statement the script holds),
		// sqlite3_close() refused with SQLITE_BUSY and the connection was let go of here open, until the program ended (its file stayed
		// open and couldn't be deleted). It now closes once its last statement is finalized.
		ret = sqlite_close_connection(db); // In the authorizer of a call using it, once that call has returned, see sqlite_call.
		db = NULL;
	}
	return ret;
}
int sqlite3DB::open(const std::string& filename, int mode) {
	init_sqlite(); // The extensions are registered for this connection too: only the constructor without a file name registered them.
	if (db) close(); // A database already open was overwritten without being closed, and stayed open.
	int ret = sqlite3_open_v2(filename.c_str(), &db, mode, NULL);
	// sqlite3_open_v2() gives a handle even when it fails, which every call then refuses (it is closed as an open one is); the database
	// read as active.
	open_failed = ret != SQLITE_OK;
	return ret;
}
sqlite3statement* sqlite3DB::prepare(const std::string& statement, int* statement_tail) {
	sqlite3_stmt* st = NULL;
	const char* tail = NULL;
	if (!db) return NULL;
	std::shared_ptr<sqlite3db_link> statement_link = link; // Taken first: the authorizer can let go of this object, see sqlite_call.
	int err;
	{
		sqlite_call call(db, this);
		err = sqlite3_prepare_v2(db, statement.c_str(), statement.size(), &st, &tail);
		if (call.error) sqlite3_finalize(st);
		call.throw_error();
	}
	if (err != SQLITE_OK) return nullptr;
	sqlite3statement* ret = NULL;
	if (st) {
		try {
			ret = new sqlite3statement(st);
		} catch (...) {
			sqlite3_finalize(st); // Was never finalized.
			throw;
		}
		ret->link = statement_link;
	}
	if (tail && statement_tail)
		*statement_tail = (tail - statement.c_str());
	return ret;
}
int sqlite3DB::execute(const std::string& statements, CScriptArray* results) {
	// The array is this function's to let go of (AngelScript passes a handle argument with a reference of its own): it never was, so every
	// array given here stayed, with all its rows, for good.
	struct results_hold {
		CScriptArray* a;
		~results_hold() {
			if (a) a->Release();
		}
	} hold{results};
	sqlite_call call(db, this);
	int ret = sqlite3_exec(db, statements.c_str(), (results ? sqlite3exec_callback : NULL), results, NULL);
	call.throw_error();
	return ret;
}
asINT64 sqlite3DB::get_rows_changed() { return db ? sqlite3_changes(db) : 0; }
asINT64 sqlite3DB::get_total_rows_changed() { return db ? sqlite3_total_changes(db) : 0; }
int sqlite3DB::limit(int id, int val) { return db ? sqlite3_limit(db, id, val) : -1; }
int sqlite3DB::set_authorizer(asIScriptFunction* auth, const std::string& user_data) {
	// The function is this function's to let go of, as the array is execute()'s: it was kept for good when no database was open, or the
	// user data couldn't be copied.
	if (!db) {
		if (auth) auth->Release();
		return -1;
	}
	std::string data;
	try {
		data = user_data;
	} catch (...) {
		if (auth) auth->Release();
		throw;
	}
	// The previous function is let go of last: it was let go of before the new one was stored, and its destructor (a delegate's object)
	// calling set_authorizer() or close() let go of it a second time.
	asIScriptFunction* previous = authorizer;
	authorizer = auth;
	authorizer_user_data.swap(data);
	int ret = sqlite3_set_authorizer(db, (auth ? sqlite_authorizer_callback : NULL), link.get());
	if (previous) previous->Release();
	return ret;
}
asINT64 sqlite3DB::get_last_insert_rowid() { return db ? sqlite3_last_insert_rowid(db) : 0; }
void sqlite3DB::set_last_insert_rowid(asINT64 val) { if (db) sqlite3_set_last_insert_rowid(db, val); }
int sqlite3DB::get_last_error() { return db ? sqlite3_errcode(db) : -1; }
std::string sqlite3DB::get_last_error_text() { return db ? stdstr(sqlite3_errmsg(db)) : ""; }

sqlite3DB* new_sqlite3() { return new sqlite3DB(); }
sqlite3DB* new_sqlite3open(const std::string& filename, int mode) { return new sqlite3DB(filename, mode); }

void RegisterSqlite3(asIScriptEngine* engine) {
	engine->SetDefaultAccessMask(NVGT_SUBSYSTEM_SQLITE3);
	engine->RegisterObjectType(_O("sqlite3statement"), 0, asOBJ_REF);
	engine->RegisterObjectBehaviour(_O("sqlite3statement"), asBEHAVE_ADDREF, _O("void f()"), asMETHOD(sqlite3statement, add_ref), asCALL_THISCALL);
	engine->RegisterObjectBehaviour(_O("sqlite3statement"), asBEHAVE_RELEASE, _O("void f()"), asMETHOD(sqlite3statement, release), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3statement"), _O("int step()"), asMETHOD(sqlite3statement, step), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3statement"), _O("int reset()"), asMETHOD(sqlite3statement, reset), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3statement"), _O("string get_expanded_sql_statement() property"), asMETHOD(sqlite3statement, get_expanded_sql_statement), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3statement"), _O("string get_sql_statement() property"), asMETHOD(sqlite3statement, get_sql_statement), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3statement"), _O("int get_bind_param_count() property"), asMETHOD(sqlite3statement, get_bind_param_count), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3statement"), _O("int get_column_count() property"), asMETHOD(sqlite3statement, get_column_count), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3statement"), _O("int bind_blob(int, const string&in, bool=true)"), asMETHOD(sqlite3statement, bind_blob), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3statement"), _O("int bind_double(int, double)"), asMETHOD(sqlite3statement, bind_double), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3statement"), _O("int bind_int(int, int)"), asMETHOD(sqlite3statement, bind_int), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3statement"), _O("int bind_int64(int, int64)"), asMETHOD(sqlite3statement, bind_int64), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3statement"), _O("int bind_null(int)"), asMETHOD(sqlite3statement, bind_null), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3statement"), _O("int bind_param_index(const string&in)"), asMETHOD(sqlite3statement, bind_param_index), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3statement"), _O("string bind_param_name(int)"), asMETHOD(sqlite3statement, bind_param_name), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3statement"), _O("int bind_text(int, const string&in, bool=true)"), asMETHOD(sqlite3statement, bind_text), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3statement"), _O("int clear_bindings()"), asMETHOD(sqlite3statement, clear_bindings), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3statement"), _O("string column_blob(int)"), asMETHOD(sqlite3statement, column_blob), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3statement"), _O("int column_bytes(int)"), asMETHOD(sqlite3statement, column_bytes), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3statement"), _O("string column_decltype(int)"), asMETHOD(sqlite3statement, column_decltype), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3statement"), _O("double column_double(int)"), asMETHOD(sqlite3statement, column_double), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3statement"), _O("int column_int(int)"), asMETHOD(sqlite3statement, column_int), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3statement"), _O("int64 column_int64(int)"), asMETHOD(sqlite3statement, column_int64), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3statement"), _O("string column_name(int)"), asMETHOD(sqlite3statement, column_name), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3statement"), _O("int column_type(int)"), asMETHOD(sqlite3statement, column_type), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3statement"), _O("string column_text(int)"), asMETHOD(sqlite3statement, column_text), asCALL_THISCALL);
	engine->RegisterFuncdef(_O("int sqlite3authorizer(string, int, string, string, string, string)"));
	engine->RegisterObjectType(_O("sqlite3"), 0, asOBJ_REF);
	engine->RegisterObjectBehaviour(_O("sqlite3"), asBEHAVE_FACTORY, _O("sqlite3@ db()"), asFUNCTION(new_sqlite3), asCALL_CDECL);
	engine->RegisterObjectBehaviour(_O("sqlite3"), asBEHAVE_FACTORY, _O("sqlite3@ db(const string&in, int=6)"), asFUNCTION(new_sqlite3open), asCALL_CDECL);
	engine->RegisterObjectBehaviour(_O("sqlite3"), asBEHAVE_ADDREF, _O("void f()"), asMETHOD(sqlite3DB, add_ref), asCALL_THISCALL);
	engine->RegisterObjectBehaviour(_O("sqlite3"), asBEHAVE_RELEASE, _O("void f()"), asMETHOD(sqlite3DB, release), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3"), _O("int close()"), asMETHOD(sqlite3DB, close), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3"), _O("int open(const string&in, int=6)"), asMETHOD(sqlite3DB, open), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3"), _O("sqlite3statement@ prepare(const string&in, int&out=void)"), asMETHOD(sqlite3DB, prepare), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3"), _O("int execute(const string&in, string[][]@=null)"), asMETHOD(sqlite3DB, execute), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3"), _O("int64 get_rows_changed() property"), asMETHOD(sqlite3DB, get_rows_changed), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3"), _O("int64 get_total_rows_changed() property"), asMETHOD(sqlite3DB, get_total_rows_changed), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3"), _O("int limit(int id, int val)"), asMETHOD(sqlite3DB, limit), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3"), _O("int set_authorizer(sqlite3authorizer@, const string&in=\"\")"), asMETHOD(sqlite3DB, set_authorizer), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3"), _O("int64 get_last_insert_rowid() property"), asMETHOD(sqlite3DB, get_last_insert_rowid), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3"), _O("void set_last_insert_rowid(int64) property"), asMETHOD(sqlite3DB, set_last_insert_rowid), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3"), _O("int get_last_error()"), asMETHOD(sqlite3DB, get_last_error), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3"), _O("string get_last_error_text()"), asMETHOD(sqlite3DB, get_last_error_text), asCALL_THISCALL);
	engine->RegisterObjectMethod(_O("sqlite3"), _O("bool get_active() property"), asMETHOD(sqlite3DB, active), asCALL_THISCALL);
}

plugin_main(nvgt_plugin_shared* shared) {
	prepare_plugin(shared);
	if (const auto rc = sqlite3_initialize(); rc != SQLITE_OK) {
		return false;
	}
	g_ScriptEngine = shared->script_engine;
	RegisterSqlite3(shared->script_engine);
	RegisterScriptPack(shared->script_engine);
	return true;
}
