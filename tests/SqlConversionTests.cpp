#include "SqlConversion.h"
#include <cassert>
#include <iostream>

#ifdef NDEBUG
#error Assertions required
#endif

int main()
{
    sqlite3 *db = nullptr;
    assert(sqlite3_open(":memory:", &db)==SQLITE_OK);
    unsigned tests = 0;
    auto prepare = [&](const std::string &sql) {
        sqlite3_stmt *stmt = nullptr;
        assert(sqlite3_prepare_v2(db,sql.c_str(),-1,&stmt,nullptr)==SQLITE_OK);
        return stmt;
    };
    auto matrix = [&](std::string expression, std::string expected) {
        unsigned i = 0;
        for (auto type : {"INTEGER","REAL","TEXT","BLOB","NUMERIC"})
        {
            auto ddl = std::string("DROP TABLE IF EXISTS dst; CREATE TABLE dst(v ")+type+")";
            assert(sqlite3_exec(db,ddl.c_str(),nullptr,nullptr,nullptr)==SQLITE_OK);
            auto source = prepare("SELECT "+expression);
            auto insert = prepare("INSERT INTO dst VALUES(?)");
            auto actual = prepare("SELECT v FROM dst");
            assert(sqlite3_step(source)==SQLITE_ROW);
            auto match = SqlConversion::Match::Different;
            int rc = SqlConversion::bind(source,0,insert,1,type);
            if (rc==SQLITE_OK)
            {
                assert(sqlite3_step(insert)==SQLITE_DONE);
                assert(sqlite3_step(actual)==SQLITE_ROW);
                match = SqlConversion::compare(source,0,actual,type);
            }
            else
                assert(rc==SQLITE_MISMATCH);
            if ((match==SqlConversion::Match::Equal)!=(expected[i++]=='Y'))
            {
                std::cerr << expression << " to " << type << '\n';
                return SQLITE_ERROR;
            }
            for (auto stmt : {source,insert,actual})
                assert(sqlite3_finalize(stmt)==SQLITE_OK);
            ++tests;
        }
        return SQLITE_OK;
    };
    for (auto input : {"NULL"})
        assert(matrix(input,"YYYYY")==SQLITE_OK);
    for (auto input : {"1","9007199254740994","-9223372036854775808"})
        assert(matrix(input,"YYY-Y")==SQLITE_OK);
    for (auto input : {"9007199254740993","9223372036854775807"})
        assert(matrix(input,"Y-Y-Y")==SQLITE_OK);
    for (auto input : {"1.5","5e-324","9223372036854775808.0"})
        assert(matrix(input,"-YY-Y")==SQLITE_OK);
    assert(matrix("1.0","YYY--")==SQLITE_OK);
    assert(matrix("-0.0","-YY-Y")==SQLITE_OK);
    assert(matrix("1e999","----Y")==SQLITE_OK);
    assert(matrix("x'00FF'","---YY")==SQLITE_OK);
    assert(matrix("'1'","Y-Y--")==SQLITE_OK);
    assert(matrix("'1.0'","-YY--")==SQLITE_OK);
    assert(matrix("'1'||char(0)","--Y--")==SQLITE_OK);
    assert(matrix("'-0.0'","-YY--")==SQLITE_OK);
    for (auto input : {"'01'","' 1'","'+1'","'1.00'","'9223372036854775808'"})
        assert(matrix(input,"--Y--")==SQLITE_OK);
    for (auto input : {"'NaN'","'Inf'","'1,5'","CAST(x'ff00' AS TEXT)"})
        assert(matrix(input,"--Y-Y")==SQLITE_OK);
    assert(sqlite3_close(db)==SQLITE_OK);
    std::cout << tests << " conversion checks passed\n";
}
