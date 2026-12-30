// DuckDB 8d78114e90a53823803660bf821f6073ac87da8c, copyright Stichting DuckDB Foundation.

// DuckDB v2.0.1, test/api/capi/v1/test_capi_data_chunk.cpp, lines 709-726. See compat/duckdb/DUCKDB-LICENSE.
#line 709 "test/api/capi/v1/test_capi_data_chunk.cpp"
TEST_CASE("Test writing embedded nulls to VARCHAR vector", "[capi]") {
	duckdb_logical_type type = duckdb_create_logical_type(DUCKDB_TYPE_VARCHAR);
	duckdb_logical_type types[] = {type};

	auto chunk = duckdb_create_data_chunk(types, 1);
	duckdb_destroy_logical_type(&type);
	duckdb_data_chunk_set_size(chunk, 1);
	auto vector = duckdb_data_chunk_get_vector(chunk, 0);

	// String with embedded nulls is valid UTF-8 and should be accepted.
	string with_nulls("hello\0world", 11);
	duckdb_vector_assign_string_element_len(vector, 0, with_nulls.c_str(), with_nulls.length());

	auto string_data = static_cast<duckdb_string_t *>(duckdb_vector_get_data(vector));
	REQUIRE(duckdb_string_t_length(string_data[0]) == 11);

	duckdb_destroy_data_chunk(&chunk);
}

// DuckDB v2.0.1, test/api/capi/v1/test_capi_data_chunk.cpp, lines 728-760. See compat/duckdb/DUCKDB-LICENSE.
#line 728 "test/api/capi/v1/test_capi_data_chunk.cpp"
TEST_CASE("Test vector assign null truncation vs length version", "[capi]") {
	duckdb_logical_type type = duckdb_create_logical_type(DUCKDB_TYPE_VARCHAR);
	duckdb_logical_type types[] = {type};

	auto chunk = duckdb_create_data_chunk(types, 1);
	duckdb_destroy_logical_type(&type);
	duckdb_data_chunk_set_size(chunk, 1);
	auto vector = duckdb_data_chunk_get_vector(chunk, 0);

	// duckdb_vector_assign_string_element uses strlen, truncates at first null byte.
	duckdb_vector_assign_string_element(vector, 0, "hello\0world");
	auto string_data = static_cast<duckdb_string_t *>(duckdb_vector_get_data(vector));
	REQUIRE(duckdb_string_t_length(string_data[0]) == 5);

	// duckdb_vector_assign_string_element_len preserves the full content including embedded nulls.
	string full("hello\0world", 11);
	duckdb_vector_assign_string_element_len(vector, 0, full.c_str(), full.length());
	string_data = static_cast<duckdb_string_t *>(duckdb_vector_get_data(vector));
	REQUIRE(duckdb_string_t_length(string_data[0]) == 11);

	// Leading null byte — non-len version sees empty string.
	duckdb_vector_assign_string_element(vector, 0, "\0trailing");
	string_data = static_cast<duckdb_string_t *>(duckdb_vector_get_data(vector));
	REQUIRE(duckdb_string_t_length(string_data[0]) == 0);

	// Same bytes via _len version preserves all 9 bytes.
	string leading_null("\0trailing", 9);
	duckdb_vector_assign_string_element_len(vector, 0, leading_null.c_str(), leading_null.length());
	string_data = static_cast<duckdb_string_t *>(duckdb_vector_get_data(vector));
	REQUIRE(duckdb_string_t_length(string_data[0]) == 9);

	duckdb_destroy_data_chunk(&chunk);
}

// DuckDB v2.0.1, test/api/capi/v1/test_capi_prepared.cpp, lines 314-366. See compat/duckdb/DUCKDB-LICENSE.
#line 314 "test/api/capi/v1/test_capi_prepared.cpp"
TEST_CASE("Test duckdb_prepared_statement return value APIs", "[capi]") {
	duckdb_database db;
	duckdb_connection conn;
	duckdb_prepared_statement stmt;
	REQUIRE(duckdb_open("", &db) == DuckDBSuccess);
	REQUIRE(duckdb_connect(db, &conn) == DuckDBSuccess);

	// Unambiguous return column types
	REQUIRE(duckdb_prepare(conn, "select $1::TEXT, $2::integer, $3::BOOLEAN, $4::FLOAT, $5::DOUBLE", &stmt) ==
	        DuckDBSuccess);

	REQUIRE(duckdb_prepared_statement_column_count(stmt) == 5);
	auto expected_types = {DUCKDB_TYPE_VARCHAR, DUCKDB_TYPE_INTEGER, DUCKDB_TYPE_BOOLEAN, DUCKDB_TYPE_FLOAT,
	                       DUCKDB_TYPE_DOUBLE};

	for (idx_t i = 0; i < 5; i++) {
		REQUIRE(duckdb_prepared_statement_column_type(stmt, i) == *std::next(expected_types.begin(), i));
		auto logical_type = duckdb_prepared_statement_column_logical_type(stmt, i);
		REQUIRE(logical_type);
		REQUIRE(duckdb_get_type_id(logical_type) == *std::next(expected_types.begin(), i));
		duckdb_destroy_logical_type(&logical_type);
	}

	auto column_name = duckdb_prepared_statement_column_name(stmt, 0);
	std::string col_name_str = column_name;
	duckdb_free((void *)column_name);
	REQUIRE(col_name_str == "CAST($1 AS TEXT)");

	duckdb_destroy_prepare(&stmt);

	// Return columns contain ambiguous types
	REQUIRE(duckdb_prepare(conn, "select $1::TEXT, $2::integer, $3, $4::BOOLEAN, $5::FLOAT, $6::DOUBLE", &stmt) ==
	        DuckDBSuccess);

	REQUIRE(duckdb_prepared_statement_column_count(stmt) == 1);
	REQUIRE(duckdb_prepared_statement_column_type(stmt, 0) == DUCKDB_TYPE_INVALID);

	auto logical_type = duckdb_prepared_statement_column_logical_type(stmt, 0);
	REQUIRE(logical_type);
	REQUIRE(duckdb_get_type_id(logical_type) == DUCKDB_TYPE_INVALID);
	duckdb_destroy_logical_type(&logical_type);

	auto col_name_ptr = duckdb_prepared_statement_column_name(stmt, 0);
	col_name_str = col_name_ptr;
	duckdb_free((void *)col_name_ptr);
	REQUIRE(col_name_str == "unknown");
	REQUIRE(duckdb_prepared_statement_column_name(stmt, 1) == nullptr);
	REQUIRE(duckdb_prepared_statement_column_name(stmt, 5) == nullptr);

	duckdb_destroy_prepare(&stmt);
	duckdb_disconnect(&conn);
	duckdb_close(&db);
}

// DuckDB v2.0.1, test/api/capi/v1/test_capi_prepared.cpp, lines 402-437. See compat/duckdb/DUCKDB-LICENSE.
#line 402 "test/api/capi/v1/test_capi_prepared.cpp"
TEST_CASE("Test duckdb_param_type with nested casts", "[capi]") {
	duckdb_database db;
	duckdb_connection conn;
	duckdb_prepared_statement stmt;

	REQUIRE(duckdb_open("", &db) == DuckDBSuccess);
	REQUIRE(duckdb_connect(db, &conn) == DuckDBSuccess);

	// Single cast: parameter type is the inner cast target.
	REQUIRE(duckdb_prepare(conn, "SELECT CAST($1 AS INTEGER)", &stmt) == DuckDBSuccess);
	REQUIRE(duckdb_param_type(stmt, 1) == DUCKDB_TYPE_INTEGER);
	duckdb_destroy_prepare(&stmt);

	// Nested cast: parameter type should still be the innermost cast target.
	REQUIRE(duckdb_prepare(conn, "SELECT CAST(CAST($1 AS INTEGER) AS VARCHAR)", &stmt) == DuckDBSuccess);
	REQUIRE(duckdb_param_type(stmt, 1) == DUCKDB_TYPE_INTEGER);
	duckdb_destroy_prepare(&stmt);

	REQUIRE(duckdb_prepare(conn, "SELECT CAST(CAST($1 AS TIMESTAMPTZ) AS VARCHAR)", &stmt) == DuckDBSuccess);
	REQUIRE(duckdb_param_type(stmt, 1) == DUCKDB_TYPE_TIMESTAMP_TZ);
	duckdb_destroy_prepare(&stmt);

	// Triple-nested cast: still pinned by the innermost target.
	REQUIRE(duckdb_prepare(conn, "SELECT CAST(CAST(CAST($1 AS INTEGER) AS BIGINT) AS VARCHAR)", &stmt) ==
	        DuckDBSuccess);
	REQUIRE(duckdb_param_type(stmt, 1) == DUCKDB_TYPE_INTEGER);
	duckdb_destroy_prepare(&stmt);

	// Multiple independent casts on the same parameter remain ambiguous and invalidate.
	REQUIRE(duckdb_prepare(conn, "SELECT $1::INTEGER + $1::BIGINT", &stmt) == DuckDBSuccess);
	REQUIRE(duckdb_param_type(stmt, 1) == DUCKDB_TYPE_INVALID);
	duckdb_destroy_prepare(&stmt);

	duckdb_disconnect(&conn);
	duckdb_close(&db);
}
