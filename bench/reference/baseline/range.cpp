// DuckDB exploration benchmark. C++17 driver, DuckDB C ABI, closed-loop requests.
#include "duckdb.h"
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
using namespace std;
using Clock = chrono::steady_clock;
constexpr int W = 4096, Warm = 20;
constexpr int64_t M = 1009;
struct Case { const char* name; int n; int multiplier; };
constexpr Case workloads[] = {{"small",16384,1},{"ordered",1048576,1},{"scattered",1048576,15485863}};

static void require(bool ok, const char *why) {
    if (!ok) { cerr << (why ? why : "Unexpected DuckDB error") << endl; exit(1); }
}
static int64_t prefix(int64_t end) {
    const int64_t r = end % M;
    return (end / M) * M * (M+1) / 2 + r * (r+1) / 2;
}
static void setup(duckdb_connection c, const string& sql) {
    duckdb_result r{};
    auto state = duckdb_query(c, sql.c_str(), &r);
    require(state == DuckDBSuccess, duckdb_result_error(&r));
    duckdb_destroy_result(&r);
}
struct Gate {
    mutex mu;
    condition_variable cv;
    int remaining;
    Clock::time_point begin;
    explicit Gate(int n) : remaining(n) {}
    void arrive() {
        unique_lock<mutex> lock(mu);
        if (!--remaining) { begin = Clock::now(); cv.notify_all(); }
        else cv.wait(lock, [&]{ return remaining == 0; });
    }
};
static int64_t one(duckdb_connection c, duckdb_prepared_statement stmt,
                   const string& head, int64_t lo) {
    duckdb_result r{};
    duckdb_state rc;
    if (stmt) {
        require(duckdb_bind_int64(stmt, 1, lo) == DuckDBSuccess &&
                duckdb_bind_int64(stmt, 2, lo + W) == DuckDBSuccess, "bind error");
        rc = duckdb_execute_prepared(stmt, &r);
    } else {
        string sql = head + to_string(lo) + " AND event_id < " + to_string(lo+W);
        rc = duckdb_query(c, sql.c_str(), &r);
    }
    require(rc == DuckDBSuccess, duckdb_result_error(&r));
    require(duckdb_column_count(&r)==1 && duckdb_column_type(&r,0)==DUCKDB_TYPE_BIGINT, "expected BIGINT");
    auto chunk = duckdb_fetch_chunk(r);
    require(chunk && duckdb_data_chunk_get_size(chunk)==1, "expected one row");
    auto column = duckdb_data_chunk_get_vector(chunk,0);
    auto valid = duckdb_vector_get_validity(column);
    require(!valid || duckdb_validity_row_is_valid(valid,0), "unexpected NULL");
    int64_t result = static_cast<int64_t*>(duckdb_vector_get_data(column))[0];
    duckdb_destroy_data_chunk(&chunk);
    require(!duckdb_fetch_chunk(r) && !duckdb_result_error(&r), "extra row or result error");
    duckdb_destroy_result(&r);
    return result;
}
static void run(duckdb_database db, Case w, int readers, int samples, int trial, bool prepared) {
    const string head = string("SELECT CAST(SUM(amount) AS BIGINT) FROM ") +
        w.name + " WHERE event_id >= ";
    Gate gate(readers), finish(readers);
    vector<thread> workers;
    vector<double> us(readers*samples);
    for (int j=0; j<readers; ++j) workers.emplace_back([&,j]{
        duckdb_connection c{};
        require(duckdb_connect(db,&c)==DuckDBSuccess, "connection error");
        duckdb_prepared_statement stmt{};
        if (prepared) {
            auto rc = duckdb_prepare(c,(head+"? AND event_id < ?").c_str(),&stmt);
            require(rc==DuckDBSuccess, duckdb_prepare_error(stmt));
        }
        uint32_t seed = 379u + 457u*j + 8651u*trial;
        for (int i=-Warm; i<samples; ++i) {
            if (i==0) gate.arrive();
            seed = seed*1664525u + 1013904223u;
            const int64_t lo = seed % (w.n - W + 1);
            const int64_t expected = prefix(lo+W) - prefix(lo);
            const auto start = Clock::now();
            const auto sum = one(c,stmt,head,lo);
            const auto end = Clock::now();
            require(sum==expected,"incorrect range sum");
            if (i>=0) us[j*samples+i] = chrono::duration<double,micro>(end-start).count();
        }
        finish.arrive();
        if (stmt) duckdb_destroy_prepare(&stmt);
        duckdb_disconnect(&c);
    });
    for (auto& worker : workers) worker.join();
    const double sec = chrono::duration<double>(finish.begin-gate.begin).count();
    sort(us.begin(),us.end());
    auto p = [&](int pc){ return us[(us.size()*pc+99)/100-1]; };
    printf("%s,%d,%s,%d,%d,%s,%d,%zu,%.2f,%.2f,%.2f,%.2f\n",
        duckdb_library_version(),trial,w.name,w.n,W,prepared?"prepared":"adhoc",readers,
        us.size(),p(50),p(95),p(99),us.size()/sec);
    fflush(stdout);
}
extern "C" int run_baseline(int samples, int trials) {
    require(samples>=1 && samples<=100000 && trials>0 && trials<=100, "invalid iteration count");
    duckdb_config config{};
    require(duckdb_create_config(&config)==DuckDBSuccess,"config error");
    require(duckdb_set_config(config,"threads","4")==DuckDBSuccess,"thread setting error");
    duckdb_database db{};
    char *error=nullptr;
    const auto rc=duckdb_open_ext(nullptr,&db,config,&error);
    require(rc==DuckDBSuccess,error);
    duckdb_destroy_config(&config);
    duckdb_connection master{};
    require(duckdb_connect(db,&master)==DuckDBSuccess,"connection error");
    setup(master,"SET preserve_insertion_order=true");
    for (auto w:workloads) {
        setup(master, string("CREATE TABLE ")+w.name+
            " AS SELECT x AS event_id, x % 1009 + 1 AS amount FROM (SELECT (i * "+
            to_string(w.multiplier)+"::BIGINT) % "+to_string(w.n)+
            " AS x FROM range("+to_string(w.n)+") AS r(i) ORDER BY i) q");
    }
    puts("duckdb,trial,layout,rows,width,mode,readers,checks,p50_us,p95_us,p99_us,qps");
    for (int trial=1; trial<=trials; ++trial) {
        for (int k=0; k<3; ++k) {
            const Case w=workloads[(trial-1+k)%3];
            if (trial%2) run(db,w,1,samples,trial,false);
            for(int j=0;j<3;++j) run(db,w,1 << (2*((j+trial-1)%3)),samples,trial,true);
            if (!(trial%2)) run(db,w,1,samples,trial,false);
        }
    }
    duckdb_disconnect(&master);
    duckdb_close(&db);
    return 0;
}
#ifndef TEAL_REFERENCE_LIBRARY
int main(int argc,char**argv) {
    return run_baseline(argc>1 ? stoi(argv[1]) : 200, argc>2 ? stoi(argv[2]) : 3);
}
#endif
