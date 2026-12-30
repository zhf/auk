// Additional unmodified cases from DuckDB 8d78114e90a53823803660bf821f6073ac87da8c.
// Copyright Stichting DuckDB Foundation. See compat/duckdb/DUCKDB-LICENSE.

// DuckDB v2.0.1, test/api/capi/v1/test_capi_prepared.cpp, lines 368-400. See compat/duckdb/DUCKDB-LICENSE.
TEST_CASE("Test duckdb_param_type and duckdb_param_logical_type", "[capi]") {
	duckdb_database db;
	duckdb_connection conn;
	duckdb_prepared_statement stmt;

	REQUIRE(duckdb_open("", &db) == DuckDBSuccess);
	REQUIRE(duckdb_connect(db, &conn) == DuckDBSuccess);
	REQUIRE(duckdb_prepare(conn, "select $1::integer, $2::integer", &stmt) == DuckDBSuccess);

	auto logical_type = duckdb_param_logical_type(stmt, 2);
	REQUIRE(logical_type);
	REQUIRE(duckdb_get_type_id(logical_type) == DUCKDB_TYPE_INTEGER);
	duckdb_destroy_logical_type(&logical_type);

	REQUIRE(duckdb_param_type(stmt, 2) == DUCKDB_TYPE_INTEGER);
	REQUIRE(duckdb_bind_null(stmt, 1) == DuckDBSuccess);
	REQUIRE(duckdb_bind_int32(stmt, 2, 10) == DuckDBSuccess);

	REQUIRE(!duckdb_param_logical_type(nullptr, 2));
	REQUIRE(duckdb_param_type(nullptr, 2) == DUCKDB_TYPE_INVALID);
	REQUIRE(!duckdb_param_logical_type(stmt, 2000));
	REQUIRE(duckdb_param_type(stmt, 2000) == DUCKDB_TYPE_INVALID);

	duckdb_result result;
	REQUIRE(duckdb_execute_prepared(stmt, &result) == DuckDBSuccess);
	REQUIRE(duckdb_param_type(stmt, 2) == DUCKDB_TYPE_INTEGER);
	duckdb_clear_bindings(stmt);
	duckdb_destroy_result(&result);

	duckdb_destroy_prepare(&stmt);
	duckdb_disconnect(&conn);
	duckdb_close(&db);
}

// DuckDB v2.0.1, test/api/capi/v1/test_starting_database.cpp, lines 18-36. See compat/duckdb/DUCKDB-LICENSE.
TEST_CASE("Multiple In-Memory DB Start Up and Shutdown", "[multiplestartup]") {
	duckdb_database database[10];
	duckdb_connection connection[100];

	// open and close 10 databases
	// and open 10 connections per database
	for (size_t i = 0; i < 10; i++) {
		REQUIRE(duckdb_open(NULL, &database[i]) == DuckDBSuccess);
		for (size_t j = 0; j < 10; j++) {
			REQUIRE(duckdb_connect(database[i], &connection[i * 10 + j]) == DuckDBSuccess);
		}
	}
	for (size_t i = 0; i < 10; i++) {
		for (size_t j = 0; j < 10; j++) {
			duckdb_disconnect(&connection[i * 10 + j]);
		}
		duckdb_close(&database[i]);
	}
}

// DuckDB v2.0.1, test/api/capi/v1/test_starting_database.cpp, lines 7-16. See compat/duckdb/DUCKDB-LICENSE.
TEST_CASE("Simple In-Memory DB Start Up and Shutdown", "[simplestartup]") {
	duckdb_database database;
	duckdb_connection connection;

	// open and close a database in in-memory mode
	REQUIRE(duckdb_open(NULL, &database) == DuckDBSuccess);
	REQUIRE(duckdb_connect(database, &connection) == DuckDBSuccess);
	duckdb_disconnect(&connection);
	duckdb_close(&database);
}

// DuckDB v2.0.1, test/api/capi/v1/test_without_disabled_functions.cpp, lines 7-38. See compat/duckdb/DUCKDB-LICENSE.
TEST_CASE("Test without deprecated or future moved functions", "[capi]") {
	duckdb_database database;
	duckdb_connection connection;
	duckdb_prepared_statement statement;
	duckdb_result result;

	REQUIRE(duckdb_open(NULL, &database) == DuckDBSuccess);
	REQUIRE(duckdb_connect(database, &connection) == DuckDBSuccess);
	REQUIRE(duckdb_prepare(connection, "SELECT ?::INTEGER AS a", &statement) == DuckDBSuccess);
	REQUIRE(duckdb_bind_int32(statement, 1, 42) == DuckDBSuccess);
	REQUIRE(duckdb_execute_prepared(statement, &result) == DuckDBSuccess);

	REQUIRE(duckdb_column_count(&result) == 1);
	REQUIRE(std::string(duckdb_column_name(&result, 0)) == "a");
	REQUIRE(duckdb_column_type(&result, 0) == DUCKDB_TYPE_INTEGER);

	auto chunk = duckdb_fetch_chunk(result);
	REQUIRE(chunk);
	auto vector = duckdb_data_chunk_get_vector(chunk, 0);
	REQUIRE(vector);
	auto validity = duckdb_vector_get_validity(vector);
	REQUIRE(duckdb_validity_row_is_valid(validity, 0));
	auto data = (int *)duckdb_vector_get_data(vector);
	REQUIRE(data);
	REQUIRE(data[0] == 42);

	duckdb_destroy_data_chunk(&chunk);
	duckdb_destroy_result(&result);
	duckdb_destroy_prepare(&statement);
	duckdb_disconnect(&connection);
	duckdb_close(&database);
}
