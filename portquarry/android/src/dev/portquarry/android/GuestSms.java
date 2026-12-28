package dev.portquarry.android;

import android.content.ContentValues;
import android.content.Context;
import android.database.Cursor;
import android.database.sqlite.SQLiteDatabase;

import java.io.File;
import java.io.IOException;
import java.util.HashSet;
import java.util.Locale;
import java.util.Set;
import java.util.UUID;

/**
 * Simulated incoming SMS for the iOS 6 guest, the same shape as an Android
 * guest's: the host menu takes a sender and text, and the message lands in
 * the guest's own store. There is no CommCenter/imagent in the guest, so
 * the row is written straight into sms.db (the data volume's
 * mobile/Library/SMS/sms.db, guest /var/mobile/Library/SMS/sms.db) and the
 * runtime then posts the message notifications so the guest refreshes.
 * Columns are filtered against the live schema, so a database Messages
 * itself created and one created here both take the same insert.
 */
final class GuestSms {
    private GuestSms() {}

    /** Writes one received SMS; returns the guest's unread count afterwards. */
    static int inject(Context context, String from, String text) throws IOException {
        String sender = from == null ? "" : from.trim();
        if (sender.isEmpty()) sender = "10086";
        File directory = new File(context.getFilesDir(), "ios6-data/mobile/Library/SMS");
        if (!directory.isDirectory() && !directory.mkdirs())
            throw new IOException("cannot create the guest SMS directory");
        File file = new File(directory, "sms.db");
        SQLiteDatabase db = SQLiteDatabase.openOrCreateDatabase(file, null);
        try {
            db.execSQL("PRAGMA busy_timeout=5000");
            ensureSchema(db);
            long date = System.currentTimeMillis() / 1000L - 978307200L; // Mac absolute time
            db.beginTransaction();
            try {
                long handle = handleId(db, sender);
                long chat = chatId(db, sender);
                ContentValues join = new ContentValues();
                join.put("chat_id", chat);
                join.put("handle_id", handle);
                db.insertWithOnConflict("chat_handle_join", null, join,
                    SQLiteDatabase.CONFLICT_IGNORE);

                ContentValues message = new ContentValues();
                message.put("guid", UUID.randomUUID().toString().toUpperCase(Locale.ROOT));
                message.put("text", text == null ? "" : text);
                message.put("handle_id", handle);
                message.put("service", "SMS");
                message.put("account", "SMS;-;");
                message.put("date", date);
                message.put("date_read", 0L);
                message.put("date_delivered", date);
                message.put("is_delivered", 1);
                message.put("is_finished", 1);
                message.put("is_from_me", 0);
                message.put("is_read", 0);
                message.put("is_sent", 0);
                message.put("error", 0);
                long messageId = insertFiltered(db, "message", message);
                if (messageId < 0) throw new IOException("sms.db refused the message row");

                ContentValues link = new ContentValues();
                link.put("chat_id", chat);
                link.put("message_id", messageId);
                db.insertWithOnConflict("chat_message_join", null, link,
                    SQLiteDatabase.CONFLICT_IGNORE);
                db.setTransactionSuccessful();
            } finally {
                db.endTransaction();
            }
            // Fold the WAL back so the guest's next open sees the row even if
            // it maps the file itself.
            try (Cursor ignored = db.rawQuery("PRAGMA wal_checkpoint(TRUNCATE)", null)) {
                ignored.moveToFirst();
            } catch (RuntimeException ignored) { }
            try (Cursor cursor = db.rawQuery(
                    "SELECT COUNT(*) FROM message WHERE is_read=0 AND is_from_me=0", null)) {
                return cursor.moveToFirst() ? cursor.getInt(0) : 1;
            }
        } finally {
            db.close();
        }
    }

    private static long handleId(SQLiteDatabase db, String sender) throws IOException {
        try (Cursor cursor = db.rawQuery(
                "SELECT ROWID FROM handle WHERE id=? AND service='SMS'",
                new String[] {sender})) {
            if (cursor.moveToFirst()) return cursor.getLong(0);
        }
        ContentValues values = new ContentValues();
        values.put("id", sender);
        values.put("service", "SMS");
        values.put("uncanonicalized_id", sender);
        long id = insertFiltered(db, "handle", values);
        if (id < 0) throw new IOException("sms.db refused the handle row");
        return id;
    }

    private static long chatId(SQLiteDatabase db, String sender) throws IOException {
        String guid = "SMS;-;" + sender;
        try (Cursor cursor = db.rawQuery(
                "SELECT ROWID FROM chat WHERE guid=?", new String[] {guid})) {
            if (cursor.moveToFirst()) return cursor.getLong(0);
        }
        ContentValues values = new ContentValues();
        values.put("guid", guid);
        values.put("style", 45); // one-to-one
        values.put("state", 3);
        values.put("chat_identifier", sender);
        values.put("service_name", "SMS");
        values.put("is_archived", 0);
        values.put("last_addressed_handle", sender);
        long id = insertFiltered(db, "chat", values);
        if (id < 0) throw new IOException("sms.db refused the chat row");
        return id;
    }

    /** Inserts only the columns the live table actually has. */
    private static long insertFiltered(SQLiteDatabase db, String table, ContentValues values) {
        Set<String> columns = new HashSet<>();
        try (Cursor cursor = db.rawQuery("PRAGMA table_info(" + table + ")", null)) {
            while (cursor.moveToNext()) columns.add(cursor.getString(1));
        }
        ContentValues kept = new ContentValues();
        for (String key : values.keySet()) {
            if (!columns.contains(key)) continue;
            Object value = values.get(key);
            if (value instanceof Long) kept.put(key, (Long) value);
            else if (value instanceof Integer) kept.put(key, (Integer) value);
            else if (value != null) kept.put(key, value.toString());
        }
        return db.insert(table, null, kept);
    }

    /**
     * The iOS 6 sms.db shape, only for a guest where Messages has not made
     * the database yet. An existing database is left exactly as it is.
     */
    private static void ensureSchema(SQLiteDatabase db) {
        db.execSQL("CREATE TABLE IF NOT EXISTS SqliteDatabaseProperties "
            + "(key TEXT, value TEXT, UNIQUE(key))");
        db.execSQL("CREATE TABLE IF NOT EXISTS handle (ROWID INTEGER PRIMARY KEY "
            + "AUTOINCREMENT UNIQUE, id TEXT NOT NULL, country TEXT, service TEXT NOT NULL, "
            + "uncanonicalized_id TEXT, UNIQUE (id, service))");
        db.execSQL("CREATE TABLE IF NOT EXISTS chat (ROWID INTEGER PRIMARY KEY AUTOINCREMENT, "
            + "guid TEXT UNIQUE NOT NULL, style INTEGER, state INTEGER, account_id TEXT, "
            + "properties BLOB, chat_identifier TEXT, service_name TEXT, room_name TEXT, "
            + "account_login TEXT, is_archived INTEGER DEFAULT 0, last_addressed_handle TEXT, "
            + "display_name TEXT, group_id TEXT)");
        db.execSQL("CREATE TABLE IF NOT EXISTS message (ROWID INTEGER PRIMARY KEY AUTOINCREMENT, "
            + "guid TEXT UNIQUE NOT NULL, text TEXT, replace INTEGER DEFAULT 0, "
            + "service_center TEXT, handle_id INTEGER DEFAULT 0, subject TEXT, country TEXT, "
            + "attributedBody BLOB, version INTEGER DEFAULT 0, type INTEGER DEFAULT 0, "
            + "service TEXT, account TEXT, account_guid TEXT, error INTEGER DEFAULT 0, "
            + "date INTEGER, date_read INTEGER, date_delivered INTEGER, "
            + "is_delivered INTEGER DEFAULT 0, is_finished INTEGER DEFAULT 0, "
            + "is_emote INTEGER DEFAULT 0, is_from_me INTEGER DEFAULT 0, "
            + "is_empty INTEGER DEFAULT 0, is_delayed INTEGER DEFAULT 0, "
            + "is_auto_reply INTEGER DEFAULT 0, is_prepared INTEGER DEFAULT 0, "
            + "is_read INTEGER DEFAULT 0, is_system_message INTEGER DEFAULT 0, "
            + "is_sent INTEGER DEFAULT 0, has_dd_results INTEGER DEFAULT 0, "
            + "is_service_message INTEGER DEFAULT 0, is_forward INTEGER DEFAULT 0, "
            + "was_downgraded INTEGER DEFAULT 0, is_archive INTEGER DEFAULT 0, "
            + "cache_has_attachments INTEGER DEFAULT 0, cache_roomnames TEXT, "
            + "was_data_detected INTEGER DEFAULT 0, was_deduplicated INTEGER DEFAULT 0, "
            + "is_audio_message INTEGER DEFAULT 0, is_played INTEGER DEFAULT 0, "
            + "date_played INTEGER, item_type INTEGER DEFAULT 0, "
            + "other_handle INTEGER DEFAULT -1, group_title TEXT, "
            + "group_action_type INTEGER DEFAULT 0, share_status INTEGER, "
            + "share_direction INTEGER, is_expirable INTEGER DEFAULT 0, "
            + "expire_state INTEGER DEFAULT 0, message_action_type INTEGER DEFAULT 0, "
            + "message_source INTEGER DEFAULT 0)");
        db.execSQL("CREATE TABLE IF NOT EXISTS attachment (ROWID INTEGER PRIMARY KEY "
            + "AUTOINCREMENT, guid TEXT UNIQUE NOT NULL, created_date INTEGER, "
            + "start_date INTEGER, filename TEXT, uti_type TEXT, mime_type TEXT, "
            + "transfer_state INTEGER, is_outgoing INTEGER DEFAULT 0, user_info BLOB, "
            + "transfer_name TEXT, total_bytes INTEGER DEFAULT 0)");
        db.execSQL("CREATE TABLE IF NOT EXISTS chat_message_join (chat_id INTEGER REFERENCES "
            + "chat (ROWID) ON DELETE CASCADE, message_id INTEGER REFERENCES message (ROWID) "
            + "ON DELETE CASCADE, PRIMARY KEY (chat_id, message_id))");
        db.execSQL("CREATE TABLE IF NOT EXISTS chat_handle_join (chat_id INTEGER REFERENCES "
            + "chat (ROWID) ON DELETE CASCADE, handle_id INTEGER REFERENCES handle (ROWID) "
            + "ON DELETE CASCADE, UNIQUE(chat_id, handle_id))");
        db.execSQL("CREATE TABLE IF NOT EXISTS message_attachment_join (message_id INTEGER "
            + "REFERENCES message (ROWID) ON DELETE CASCADE, attachment_id INTEGER REFERENCES "
            + "attachment (ROWID) ON DELETE CASCADE, UNIQUE(message_id, attachment_id))");
    }
}
