add_library(fuji_database STATIC
    fnDatabase.cpp
    DatabaseService.cpp
    SqlSettings.cpp
    SqlAdministration.cpp
    Schema.cpp
    TableRebuild.cpp
    SqlConversion.cpp
    CsvReader.cpp
    ImportValues.cpp
    ImportRow.cpp
    ReadQuery.cpp
    QueryEdits.cpp
    Persistence.cpp
    QuerySave.cpp
    QueryText.cpp
    QueryProtocol.cpp
    ConsoleSession.cpp
    ConsoleEdits.cpp
    DatabaseCatalog.cpp
    ResultSnapshot.cpp
)

target_include_directories(fuji_database PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/include
)

target_link_libraries(fuji_database PUBLIC
    fuji_sqlite
)
