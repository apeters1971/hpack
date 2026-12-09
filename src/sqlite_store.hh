#pragma once

#include <filesystem>
#include <string>
#include <sqlite3.h>
#include <stdexcept>

namespace fs = std::filesystem;

class SQLiteStore {
public:
    SQLiteStore(const fs::path& db_path) {
        if (sqlite3_open(db_path.c_str(), &db_) != SQLITE_OK) {
            throw std::runtime_error("Failed to open SQLite database: " + std::string(sqlite3_errmsg(db_)));
        }
        
        // Create table if it doesn't exist
        const char* create_sql = 
            "CREATE TABLE IF NOT EXISTS rctime ("
            "path TEXT PRIMARY KEY,"
            "value TEXT NOT NULL"
            ");";
            
        char* err_msg = nullptr;
        if (sqlite3_exec(db_, create_sql, nullptr, nullptr, &err_msg) != SQLITE_OK) {
            std::string error = err_msg;
            sqlite3_free(err_msg);
            sqlite3_close(db_);
            throw std::runtime_error("Failed to create table: " + error);
        }
    }

    ~SQLiteStore() {
        if (db_) sqlite3_close(db_);
    }

    void set(const std::string& path, const std::string& value) {
        const char* sql = "INSERT OR REPLACE INTO rctime (path, value) VALUES (?, ?);";
        sqlite3_stmt* stmt;
        
        if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
            throw std::runtime_error("Failed to prepare statement: " + std::string(sqlite3_errmsg(db_)));
        }
        
        sqlite3_bind_text(stmt, 1, path.c_str(), -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 2, value.c_str(), -1, SQLITE_STATIC);
        
        if (sqlite3_step(stmt) != SQLITE_DONE) {
            sqlite3_finalize(stmt);
            throw std::runtime_error("Failed to execute statement: " + std::string(sqlite3_errmsg(db_)));
        }
        
        sqlite3_finalize(stmt);
    }

    std::string get(const std::string& path) {
        const char* sql = "SELECT value FROM rctime WHERE path = ?;";
        sqlite3_stmt* stmt;
        
        if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
            throw std::runtime_error("Failed to prepare statement: " + std::string(sqlite3_errmsg(db_)));
        }
        
        sqlite3_bind_text(stmt, 1, path.c_str(), -1, SQLITE_STATIC);
        
        std::string result;
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            result = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        }
        
        sqlite3_finalize(stmt);
        return result;
    }

private:
    sqlite3* db_ = nullptr;
}; 