#define DUCKDB_EXTENSION_MAIN

#include "map_analysis_sql.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"
#include "duckgl_extension.hpp"
#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/prepared_statement.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/sql_statement.hpp"
#include "web_encoding.hpp"
#include "simple_ui.hpp"
#include "export_ui.hpp"

#include <atomic>
#include <memory>
#include <mutex>
#include <thread>

#include "httplib_wrapper.hpp"

namespace duckdb {

static std::string GetDuckGLHTML() {
	return DUCKGL_SIMPLE_HTML;
}

class DuckGLServer {
private:
	unique_ptr<httplib::Server> server;
	std::thread server_thread;
	std::atomic<bool> running {false};
	DatabaseInstance *db_instance;
	int port;

	static string TableFilter(const httplib::Request &req, const string &table_name) {
		const auto schema = req.has_param("schema") ? req.get_param_value("schema") : "main";
		return "table_name = " + web_encoding::SqlLiteral(table_name) +
		       " AND table_schema = " + web_encoding::SqlLiteral(schema) + " AND table_catalog = " +
		       (req.has_param("catalog") ? web_encoding::SqlLiteral(req.get_param_value("catalog"))
		                                 : "current_database()");
	}

	static string GeometryExpression(const httplib::Request &req, const string &column) {
		const auto geometry = web_encoding::SqlIdentifier(column);
		const auto crs = req.has_param("source_crs") ? req.get_param_value("source_crs") : "EPSG:4326";
		if (crs == "EPSG:4326") {
			return geometry;
		}
		return "ST_Transform(" + geometry + ", " + web_encoding::SqlLiteral(crs) + ", 'EPSG:4326', true)";
	}

	static string GeoJSONError(const string &error) {
		return "{\"error\":" + web_encoding::JsonString(error) + ",\"type\":\"FeatureCollection\",\"features\":[]}";
	}

	static std::string ResultToJSON(duckdb::unique_ptr<QueryResult> result) {
		using namespace web_encoding;
		if (!result || result->HasError()) {
			return "{\"error\":" + JsonString(result ? result->GetError() : "Unknown error") + "}";
		}
		std::string json = "[";
		bool first_row = true;
		while (auto chunk = result->Fetch()) {
			for (idx_t row = 0; row < chunk->size(); row++) {
				if (!first_row)
					json += ",";
				first_row = false;
				json += "{";
				for (idx_t col = 0; col < chunk->ColumnCount(); col++) {
					if (col)
						json += ",";
					json += JsonString(result->GetNames()[col].GetIdentifierName()) + ":";
					auto value = chunk->GetValue(col, row);
					if (value.IsNull())
						json += "null";
					else if (result->GetTypes()[col].id() == LogicalTypeId::BOOLEAN)
						json += value.GetValue<bool>() ? "true" : "false";
					else if (result->GetTypes()[col].IsNumeric())
						json += JsonNumber(value.ToString());
					else
						json += JsonString(value.ToString());
				}
				json += "}";
			}
		}
		return json + "]";
	}

	static string ResultToGeoJSONWithProperties(unique_ptr<QueryResult> result) {
		if (!result || result->HasError()) {
			string err_msg = result ? result->GetError() : "Query failed";
			return "{\"error\":" + web_encoding::JsonString(err_msg) +
			       ",\"type\":\"FeatureCollection\",\"features\":[]}";
		}

		const auto &names = result->GetNames();
		const auto &types = result->GetTypes();

		string geojson = "{\"type\":\"FeatureCollection\",\"features\":[";
		bool first_feature = true;

		while (true) {
			auto chunk = result->Fetch();
			if (!chunk || chunk->size() == 0)
				break;

			for (idx_t row = 0; row < chunk->size(); row++) {
				auto geom_val = chunk->GetValue(0, row);
				if (geom_val.IsNull())
					continue;

				if (!first_feature)
					geojson += ",";

				geojson += "{\"type\":\"Feature\",";
				geojson += "\"geometry\":" + geom_val.ToString() + ",";
				geojson += "\"properties\":{";

				bool first_prop = true;
				for (idx_t col = 1; col < chunk->ColumnCount(); col++) {
					auto val = chunk->GetValue(col, row);

					if (!first_prop)
						geojson += ",";
					geojson += web_encoding::JsonString(names[col].GetIdentifierName()) + ":";

					if (val.IsNull()) {
						geojson += "null";
					} else if (types[col].id() == LogicalTypeId::BOOLEAN) {
						geojson += val.GetValue<bool>() ? "true" : "false";
					} else if (types[col].IsNumeric()) {
						geojson += web_encoding::JsonNumber(val.ToString());
					} else {
						geojson += web_encoding::JsonString(val.ToString());
					}
					first_prop = false;
				}

				geojson += "}}";
				first_feature = false;
			}
		}

		geojson += "]}";
		return geojson;
	}

public:
	DuckGLServer(DatabaseInstance *db, int port_num) : db_instance(db), port(port_num) {
	}

	~DuckGLServer() {
		Stop();
	}

	void Start(const string &host) {
		server = make_uniq<httplib::Server>();

		server->Get("/", [](const httplib::Request &, httplib::Response &res) {
			res.set_content(GetDuckGLHTML(), "text/html; charset=utf-8");
		});

		server->Get("/export.js", [](const httplib::Request &, httplib::Response &res) {
			res.set_content(DUCKGL_EXPORT_JS, "application/javascript; charset=utf-8");
		});

		server->Post("/api/query", [this](const httplib::Request &req, httplib::Response &res) {
			try {
				Connection conn(*db_instance);
				auto result = conn.Query(req.body);
				res.set_content(ResultToJSON(std::move(result)), "application/json");
			} catch (std::exception &e) {
				res.status = 500;
				res.set_content("{\"error\":" + web_encoding::JsonString(e.what()) + "}", "application/json");
			}
		});

		server->Get("/api/tables", [this](const httplib::Request &, httplib::Response &res) {
			try {
				Connection conn(*db_instance);
				auto result = conn.Query("SELECT table_name, table_schema, table_catalog "
				                         "FROM information_schema.tables "
				                         "WHERE table_schema NOT IN ('information_schema', 'pg_catalog') "
				                         "ORDER BY table_catalog, table_schema, table_name");
				res.set_content(ResultToJSON(std::move(result)), "application/json");
			} catch (std::exception &e) {
				res.status = 500;
				res.set_content("{\"error\":" + web_encoding::JsonString(e.what()) + "}", "application/json");
			}
		});

		server->Get(R"(/api/columns/(.+))", [this](const httplib::Request &req, httplib::Response &res) {
			try {
				Connection conn(*db_instance);
				auto columns = conn.Query("SELECT column_name, data_type, "
				                          "(data_type = 'GEOMETRY' OR data_type LIKE 'GEOMETRY(%') AS is_geometry "
				                          "FROM information_schema.columns WHERE " +
				                          TableFilter(req, req.matches[1]) + " ORDER BY ordinal_position");
				res.set_content(ResultToJSON(std::move(columns)), "application/json");
			} catch (std::exception &e) {
				res.status = 400;
				res.set_content("{\"error\":" + web_encoding::JsonString(e.what()) + "}", "application/json");
			}
		});

		server->Post("/api/query-map", [this](const httplib::Request &req, httplib::Response &res) {
			try {
				Connection conn(*db_instance);
				auto spatial = conn.Query("LOAD spatial");
				if (spatial->HasError()) {
					throw InvalidInputException("Spatial extension not available");
				}
				auto statements = conn.ExtractStatements(req.body);
				if (statements.size() != 1 || statements[0]->type != StatementType::SELECT_STATEMENT) {
					throw InvalidInputException("Map query requires a single SELECT statement");
				}
				const auto query = statements[0]->ToString();
				const auto source = " FROM (" + query + ") AS duckgl_source";
				auto prepared = conn.Prepare("SELECT *" + source);
				if (prepared->HasError()) {
					throw InvalidInputException(prepared->GetError());
				}
				string geometry_column;
				int best_priority = 4;
				for (idx_t col = 0; col < prepared->ColumnCount(); col++) {
					const auto type = prepared->GetTypes()[col].ToString();
					if (type != "GEOMETRY" && type.rfind("GEOMETRY(", 0) != 0) {
						continue;
					}
					const auto name = prepared->GetNames()[col].GetIdentifierName();
					if (req.has_param("geometry") && req.get_param_value("geometry") != name) {
						continue;
					}
					const auto lower_name = StringUtil::Lower(name);
					const int priority = lower_name == "geometry"   ? 0
					                     : lower_name == "geom"     ? 1
					                     : lower_name == "the_geom" ? 2
					                                                : 3;
					if (priority < best_priority) {
						geometry_column = name;
						best_priority = priority;
					}
				}
				if (best_priority == 4) {
					throw InvalidInputException(
					    "No geometry column found in query. Select a GEOMETRY column or use Automatic.");
				}
				auto result = conn.Query("SELECT ST_AsGeoJSON(" + GeometryExpression(req, geometry_column) +
				                         ") AS geojson, * EXCLUDE(" + web_encoding::SqlIdentifier(geometry_column) +
				                         ")" + source);
				res.set_content(ResultToGeoJSONWithProperties(std::move(result)), "application/json");
			} catch (std::exception &e) {
				res.status = 400;
				res.set_content(GeoJSONError(e.what()), "application/json");
			}
		});

		server->Get(R"(/api/geojson/(.+))", [this](const httplib::Request &req, httplib::Response &res) {
			try {
				string table_name = req.matches[1];
				string schema = req.has_param("schema") ? req.get_param_value("schema") : "main";
				string catalog = req.has_param("catalog") ? req.get_param_value("catalog") : "";
				Connection conn(*db_instance);

				auto load_result = conn.Query("LOAD spatial;");
				bool has_spatial = !load_result->HasError();

				if (!has_spatial) {
					res.set_content("{\"error\":\"Spatial extension not "
					                "available\",\"type\":\"FeatureCollection\",\"features\":[]}",
					                "application/json");
					return;
				}

				string check_sql =
				    "SELECT column_name FROM information_schema.columns "
				    "WHERE " +
				    TableFilter(req, table_name) +
				    (req.has_param("geometry")
				         ? " AND column_name = " + web_encoding::SqlLiteral(req.get_param_value("geometry"))
				         : "") +
				    " AND (data_type = 'GEOMETRY' OR data_type LIKE 'GEOMETRY(%') "
				    "ORDER BY CASE lower(column_name) WHEN 'geometry' THEN 0 WHEN 'geom' THEN 1 "
				    "WHEN 'the_geom' THEN 2 ELSE 3 END, ordinal_position LIMIT 1";
				auto check_result = conn.Query(check_sql);

				if (!check_result || check_result->HasError()) {
					res.set_content("{\"error\":\"Could not check "
					                "columns\",\"type\":\"FeatureCollection\",\"features\":[]}",
					                "application/json");
					return;
				}

				auto chunk = check_result->Fetch();
				if (!chunk || chunk->size() == 0) {
					res.set_content("{\"error\":\"No geometry column "
					                "found\",\"type\":\"FeatureCollection\",\"features\":[]}",
					                "application/json");
					return;
				}

				string geom_col = chunk->GetValue(0, 0).ToString();

				string sql = "SELECT ST_AsGeoJSON(" + GeometryExpression(req, geom_col) + ") as geojson, * EXCLUDE(" +
				             web_encoding::SqlIdentifier(geom_col) + ") FROM " +
				             (req.has_param("catalog") ? web_encoding::SqlIdentifier(catalog) + "." : "") +
				             web_encoding::SqlIdentifier(schema) + "." + web_encoding::SqlIdentifier(table_name);
				auto result = conn.Query(sql);

				if (result->HasError()) {
					res.set_content("{\"error\":" + web_encoding::JsonString(result->GetError()) +
					                    ",\"type\":\"FeatureCollection\",\"features\":[]}",
					                "application/json");
					return;
				}

				res.set_content(ResultToGeoJSONWithProperties(std::move(result)), "application/json");
			} catch (std::exception &e) {
				res.status = 500;
				res.set_content("{\"error\":" + web_encoding::JsonString(e.what()) +
				                    ",\"type\":\"FeatureCollection\",\"features\":[]}",
				                "application/json");
			}
		});

		Listen(host);

#ifdef __APPLE__
		system(("open http://localhost:" + std::to_string(port)).c_str());
#elif __linux__
		system(("xdg-open http://localhost:" + std::to_string(port) + " 2>/dev/null &").c_str());
#elif _WIN32
		system(("start http://localhost:" + std::to_string(port)).c_str());
#endif
	}

	// Only the trusted host chooses the published view. HTTP serves its immutable snapshot.
	int StartLayer(const string &view) {
		Connection conn(*db_instance);
		const string source = "main." + web_encoding::SqlIdentifier(view);
		auto rows = conn.Query("SELECT ST_AsGeoJSON(geometry), * EXCLUDE (geometry) FROM " + source);
		if (rows->HasError()) {
			throw InvalidInputException(rows->GetError());
		}
		auto snapshot = ResultToGeoJSONWithProperties(std::move(rows));
		server = make_uniq<httplib::Server>();
		server->Get("/api/layer",
		            [snapshot = std::move(snapshot)](const httplib::Request &req, httplib::Response &res) {
			            if (!req.params.empty() || !req.body.empty()) {
				            res.status = 400;
				            return;
			            }
			            res.set_content(snapshot, "application/geo+json");
		            });
		Listen("127.0.0.1");
		return port;
	}

	void Stop() {
		if (server) {
			server->stop();
			if (server_thread.joinable()) {
				server_thread.join();
			}
			running = false;
		}
	}

	bool IsRunning() const {
		return running;
	}

private:
	void Listen(const string &host) {
		if (port == 0) {
			port = server->bind_to_any_port(host);
		} else if (!server->bind_to_port(host, port)) {
			throw IOException("Unable to bind HTTP server to %s:%d", host, port);
		}
		if (port <= 0) {
			throw IOException("Unable to reserve HTTP port");
		}
		running = true;
		server_thread = std::thread([this]() {
			server->listen_after_bind();
			running = false;
		});
		server->wait_until_ready();
	}
};

struct EmbeddedLayerState : ClientContextState {
	std::mutex lock;
	unique_ptr<DuckGLServer> server;
};

static ScalarFunction LayerStartFunction() {
	auto function = ScalarFunction(
	    "duckgl_start_layer", {LogicalType::INTEGER, LogicalType::VARCHAR}, LogicalType::INTEGER,
	    [](DataChunk &args, ExpressionState &state, Vector &result) {
		    auto &context = state.GetContext();
		    if (!Settings::Get<EnableExternalAccessSetting>(context)) {
			    throw PermissionException("Publishing a DuckGL layer requires external access");
		    }
		    auto layer = context.registered_state->GetOrCreate<EmbeddedLayerState>("duckgl.embedded_layer");
		    std::lock_guard<std::mutex> guard(layer->lock);
		    for (idx_t i = 0; i < args.size(); i++) {
			    auto port = args.data[0].GetValue(i);
			    auto view = args.data[1].GetValue(i);
			    if (port.IsNull() || view.IsNull()) {
				    result.SetValue(i, Value(LogicalType::INTEGER));
				    continue;
			    }
			    const int number = port.GetValue<int32_t>();
			    const auto name = view.GetValue<string>();
			    if (number < 0 || number > 65535 || name.empty() || name.find('\0') != string::npos) {
				    throw InvalidInputException("Expected a port in [0, 65535] and a nonempty layer name without NUL");
			    }
			    if (layer->server) {
				    throw InvalidInputException("Stop the current embedded layer before starting another");
			    }
			    auto server = make_uniq<DuckGLServer>(&DatabaseInstance::GetDatabase(context), number);
			    result.SetValue(i, Value::INTEGER(server->StartLayer(name)));
			    layer->server = std::move(server);
		    }
	    });
	function.SetFallible();
	function.SetVolatile();
	return function;
}

static ScalarFunction LayerStopFunction() {
	auto function = ScalarFunction(
	    "duckgl_stop_layer", {}, LogicalType::BOOLEAN, [](DataChunk &args, ExpressionState &state, Vector &result) {
		    auto layer = state.GetContext().registered_state->Get<EmbeddedLayerState>("duckgl.embedded_layer");
		    for (idx_t i = 0; i < args.size(); i++) {
			    bool stopped = false;
			    if (layer) {
				    std::lock_guard<std::mutex> guard(layer->lock);
				    stopped = static_cast<bool>(layer->server);
				    layer->server.reset();
			    }
			    result.SetValue(i, Value::BOOLEAN(stopped));
		    }
	    });
	function.SetVolatile();
	return function;
}

static unique_ptr<DuckGLServer> global_server;

inline void DuckGLStartFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	result.SetVectorType(VectorType::FLAT_VECTOR);
	for (idx_t row = 0; row < args.size(); row++) {
		if (args.data[0].GetValue(row).IsNull() || args.data[1].GetValue(row).IsNull()) {
			result.SetValue(row, Value(LogicalType::VARCHAR));
			continue;
		}
		auto &context = state.GetContext();

		auto host = args.data[0].GetValue(row).ToString();
		auto port = args.data[1].GetValue(row).GetValue<int32_t>();
		if (host.empty() || host.find('\0') != std::string::npos) {
			throw InvalidInputException("HTTP host must be non-empty and contain no NUL bytes");
		}
		if (port < 1 || port > 65535) {
			throw InvalidInputException("HTTP port must be between 1 and 65535");
		}

		if (global_server && global_server->IsRunning()) {
			global_server->Stop();
		}

		auto &db = DatabaseInstance::GetDatabase(context);
		global_server = make_uniq<DuckGLServer>(&db, port);
		global_server->Start(host);

		string message = "DuckGL server started on " + host + ":" + std::to_string(port);
		result.SetValue(row, Value(message));
	}
}

inline void DuckGLStopFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	result.SetVectorType(VectorType::FLAT_VECTOR);
	for (idx_t row = 0; row < args.size(); row++) {
		if (global_server && global_server->IsRunning()) {
			global_server->Stop();
			result.SetValue(row, Value("DuckGL server stopped"));
		} else {
			result.SetValue(row, Value("No server running"));
		}
	}
}

static ScalarFunction StartFunction() {
	auto function = ScalarFunction("duckgl_start", {LogicalType::VARCHAR, LogicalType::INTEGER}, LogicalType::VARCHAR,
	                               DuckGLStartFunction);
	function.SetFallible();
	function.SetVolatile();
	return function;
}

static ScalarFunction StopFunction() {
	auto function = ScalarFunction("duckgl_stop", {}, LogicalType::VARCHAR, DuckGLStopFunction);
	function.SetVolatile();
	return function;
}

static void RegisterDocumentedFunction(ExtensionLoader &loader, ScalarFunction function, vector<string> parameter_names,
                                       string description, string example) {
	FunctionDescription docs;
	auto &signature = function.GetSignature();
	D_ASSERT(signature.GetParameterCount() == parameter_names.size());
	for (idx_t i = 0; i < parameter_names.size(); i++) {
		auto &parameter = signature.GetParameter(i);
		parameter.SetName(Identifier(parameter_names[i]));
		docs.parameter_types.push_back(parameter.GetType());
	}
	docs.parameter_names = std::move(parameter_names);
	docs.description = std::move(description);
	docs.examples.push_back(std::move(example));
	docs.categories.push_back("spatial");
	CreateScalarFunctionInfo info(std::move(function));
	info.on_conflict = OnCreateConflict::ALTER_ON_CONFLICT;
	info.descriptions.push_back(std::move(docs));
	loader.RegisterFunction(std::move(info));
}

template <class REGISTER>
static void RegisterFeatureMacros(Connection &connection, REGISTER register_macro) {
	for (auto &statement : connection.ExtractStatements(DUCKGL_FEATURE_SQL)) {
		auto &info = statement->Cast<CreateStatement>().info->Cast<CreateMacroInfo>();
		info.internal = true;
		info.temporary = true;
		register_macro(info);
	}
}

void DuckglExtension::Load(ExtensionLoader &loader) {
	Connection connection(loader.GetDatabaseInstance());
	RegisterFeatureMacros(connection, [&](CreateMacroInfo &info) { loader.RegisterFunction(info); });
	RegisterDocumentedFunction(loader, StartFunction(), {"host", "port"},
	                           "Start the DuckGL map server on the given host and port.",
	                           "duckgl_start('127.0.0.1', 8080)");
	RegisterDocumentedFunction(loader, StopFunction(), {}, "Stop the DuckGL map server and return its status.",
	                           "duckgl_stop()");
	RegisterDocumentedFunction(
	    loader, LayerStartFunction(), {"port", "view_name"},
	    "Serve a GeoJSON snapshot of a committed main-schema view on loopback and return the port. "
	    "Use port 0 for an available port and a WGS84 geometry column named geometry.",
	    "duckgl_start_layer(0, 'city_layer')");
	RegisterDocumentedFunction(loader, LayerStopFunction(), {},
	                           "Stop this connection's GeoJSON layer server and return true if it was running.",
	                           "duckgl_stop_layer()");
}

std::string DuckglExtension::Name() {
	return "duckgl";
}

std::string DuckglExtension::Version() const {
#ifdef EXT_VERSION_DUCKGL
	return EXT_VERSION_DUCKGL;
#else
	return "0.3.0";
#endif
}

} // namespace duckdb

extern "C" {

DUCKDB_EXTENSION_API void duckgl_duckdb_cpp_init(duckdb::ExtensionLoader &loader) {
	duckdb::DuckglExtension ext;
	ext.Load(loader);
}

DUCKDB_EXTENSION_API void duckgl_init(duckdb::DatabaseInstance &db) {
	duckdb::Connection con(db);
	con.BeginTransaction();

	auto &catalog = duckdb::Catalog::GetSystemCatalog(*con.context);

	duckdb::CreateScalarFunctionInfo duckgl_start_func(duckdb::StartFunction());
	catalog.CreateFunction(*con.context, duckgl_start_func);

	duckdb::CreateScalarFunctionInfo duckgl_stop_func(duckdb::StopFunction());
	catalog.CreateFunction(*con.context, duckgl_stop_func);

	duckdb::CreateScalarFunctionInfo layer_start(duckdb::LayerStartFunction());
	catalog.CreateFunction(*con.context, layer_start);
	duckdb::CreateScalarFunctionInfo layer_stop(duckdb::LayerStopFunction());
	catalog.CreateFunction(*con.context, layer_stop);

	duckdb::RegisterFeatureMacros(con,
	                              [&](duckdb::CreateMacroInfo &info) { catalog.CreateFunction(*con.context, info); });

	con.Commit();
}

DUCKDB_EXTENSION_API const char *duckgl_version() {
	return duckdb::DuckDB::LibraryVersion();
}
}
