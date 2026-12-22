INCLUDE_DIRECTORIES(${CMAKE_SOURCE_DIR}/sql ${PCRE_INCLUDE_DIRS})

IF(NOT WITHOUT_SERVER)
  MYSQL_ADD_PLUGIN(MVIEW_REWRITE mview_rewrite_plugin.cc mv_catalog.cc
    mv_expr.cc mv_filter.cc mv_match.cc mv_statement.cc
    MODULE_ONLY RECOMPILE_FOR_EMBEDDED)
ENDIF()
