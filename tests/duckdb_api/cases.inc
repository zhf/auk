// Verbatim standalone cases from DuckDB v2.0.1, test/api/capi/v1/test_capi.cpp.
// Commit 8d78114e90a53823803660bf821f6073ac87da8c, lines 687-707 and 869-end.
// Copyright Stichting DuckDB Foundation. See compat/duckdb/DUCKDB-LICENSE.
TEST_CASE("Issue #2058: Cleanup after execution of invalid SQL statement causes segmentation fault", "[capi]") {
	duckdb_database db;
	duckdb_connection con;
	duckdb_result result;
	duckdb_result result_count;

	REQUIRE(duckdb_open(NULL, &db) != DuckDBError);
	REQUIRE(duckdb_connect(db, &con) != DuckDBError);

	REQUIRE(duckdb_query(con, "CREATE TABLE integers(i INTEGER, j INTEGER);", NULL) != DuckDBError);
	REQUIRE((duckdb_query(con, "SELECT count(*) FROM integers;", &result_count) != DuckDBError));

	duckdb_destroy_result(&result_count);

	REQUIRE(duckdb_query(con, "non valid SQL", &result) == DuckDBError);

	duckdb_destroy_result(&result); // segmentation failure happens here

	duckdb_disconnect(&con);
	duckdb_close(&db);
}

TEST_CASE("Test creating DUCKDB_ERROR_INTERNAL error data", "[capi]") {
	auto error_data = duckdb_create_error_data(DUCKDB_ERROR_INTERNAL, "foo");
	REQUIRE(error_data);
	duckdb_destroy_error_data(&error_data);
}

TEST_CASE("Test creating DUCKDB_ERROR_DATA_CORRUPTION error data", "[capi]") {
	auto error_data = duckdb_create_error_data(DUCKDB_ERROR_DATA_CORRUPTION, "corrupt");
	REQUIRE(error_data);
	REQUIRE(duckdb_error_data_error_type(error_data) == DUCKDB_ERROR_DATA_CORRUPTION);
	duckdb_destroy_error_data(&error_data);
}

TEST_CASE("Test creating DUCKDB_ERROR_RESOURCE_IN_USE error data", "[capi]") {
	auto error_data = duckdb_create_error_data(DUCKDB_ERROR_RESOURCE_IN_USE, "in use");
	REQUIRE(error_data);
	REQUIRE(duckdb_error_data_error_type(error_data) == DUCKDB_ERROR_RESOURCE_IN_USE);
	duckdb_destroy_error_data(&error_data);
}
