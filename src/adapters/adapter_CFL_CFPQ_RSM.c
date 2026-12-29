// code from DanyaLitva's CFG_Bench fork
// https://github.com/DanyaLitva/CFG_bench/blob/main/testAP.c

#include "adapter_CFL_CFPQ_RSM.h"
#include "GraphBLAS.h"
#include "LAGraph.h"
#include "adapter_CFL_common.h"
#include "adapter_CFL_multsrc_common.h"
#include "parser.h"
#include "rsm_file.h"
#include <stdlib.h>
#include <string.h>

#define TRY(GrB_method)                                                                                                \
    {                                                                                                                  \
        GrB_Info LG_GrB_Info = GrB_method;                                                                             \
        if (LG_GrB_Info < GrB_SUCCESS) {                                                                               \
            fprintf(stderr, "LAGraph failure (file %s, line %d): (%d, msg: %s) \n", __FILE__, __LINE__, LG_GrB_Info,   \
                    state.msg);                                                                                        \
            return (LG_GrB_Info);                                                                                      \
        }                                                                                                              \
    }

// inner state of the adapter
typedef struct {
    RSM rsm;
    GrB_Vector *reachable;
    GrB_Matrix *adj_matrices;
    GrB_Index *sources;
    size_t sources_num;
    GrB_Index V; // Graph size
    bool batch_terminal_transitions;
    char msg[LAGRAPH_MSG_LEN];
} state_t;

static state_t state;

static GrB_Info adapter_CFL_setup(void) {
    TRY(LAGr_Init(GrB_NONBLOCKING, malloc, NULL, NULL, free, state.msg));

    return GrB_SUCCESS;
}

// prepare the adapter for use with the given parser result
// this may include converting the grammar and graph into a format suitable for the algorithm
//
// this modify ther inner state of the adapter
//
// adapter_CFL_prepare should be called just once for each config
static GrB_Info adapter_CFL_prepare(const ParserResult *parser_result, void *prepare_data) {
    CFL_CFPQ_RSM_PrepareData *data = (CFL_CFPQ_RSM_PrepareData *)prepare_data;
    ParserResult working_copy = parser_result_copy(parser_result);
    Grammar *grammar = &working_copy.grammar;
    Graph *graph = &working_copy.graph;
    SymbolList *list = &working_copy.symbols;

    grammar_to_WCNF(grammar, list);
    SymbolList terms = symbol_list_create();
    SymbolList nonterms = symbol_list_create();

    grammar_split_terms_nonterms(grammar, list, &terms, &nonterms);

    // change term indecies in graph
    for (size_t i = 0; i < graph->edge_count; i++) {
        graph->edges[i].term_index = symbol_list_get_index_str(&terms, list->symbols[graph->edges[i].term_index].label);
    }

    explode_indices_CFL(grammar, graph, &nonterms, &terms);

    // the RSM takes over "terms" even when it fails to parse
    CFG_RSM *rsm = rsm_from_file(parser_result->rsm_path, parser_result->block_count, &terms);
    if (rsm == NULL) {
        symbol_list_free(&nonterms);
        free_parser_result(&working_copy);
        return GrB_INVALID_VALUE;
    }

    GrB_Matrix *prepared_adj_matrices = calloc(rsm->terms.count, sizeof(GrB_Matrix));
    for (size_t i = 0; i < rsm->terms.count; i++) {
        TRY(GrB_Matrix_new(prepared_adj_matrices + i, GrB_BOOL, graph->node_count, graph->node_count));
    }

    GrB_Scalar true_scalar;
    TRY(GrB_Scalar_new(&true_scalar, GrB_BOOL));
    TRY(GrB_Scalar_setElement_BOOL(true_scalar, true));

    GrB_Index *row = malloc(sizeof(GrB_Index) * graph->edge_count);
    GrB_Index *col = malloc(sizeof(GrB_Index) * graph->edge_count);
    for (size_t i = 0; i < rsm->terms.count; i++) {
        int count = 0;

        for (int j = 0; j < graph->edge_count; j++) {
            if (i == graph->edges[j].term_index) {
                row[count] = graph->edges[j].u;
                col[count] = graph->edges[j].v;
                count++;
            }
        }

        TRY(GxB_Matrix_build_Scalar(prepared_adj_matrices[i], row, col, true_scalar, count));
#ifdef DEBUG_parser
        GxB_print(prepared_adj_matrices[i], 1);
#endif
    }

    state.rsm = rsm_convert_to_lagraph(rsm);
    state.adj_matrices = prepared_adj_matrices;
    state.V = graph->node_count;
    state.batch_terminal_transitions = data->batch_terminal_transitions;

    if (data->use_start_nodes) {
        state.sources_num = parser_result->start_nodes_count;
        state.sources = NULL;

        if (state.sources_num > 0) {
            state.sources = malloc(state.sources_num * sizeof(*state.sources));
            if (state.sources == NULL) {
                fprintf(stderr, "out of memory\n");
                abort();
            }
            memcpy(state.sources, parser_result->start_nodes, state.sources_num * sizeof(*state.sources));
        }
    } else {
        TRY(adapter_CFL_init_src_nodes_common(&state.sources, &state.sources_num, graph->node_count));
    }

    free(row);
    free(col);
    GrB_free(&true_scalar);

    symbol_list_free(&nonterms);

    rsm_free(rsm);
    free_parser_result(&working_copy);

    return GrB_SUCCESS;
}

// initialize output matrices
//
// this should be called before each run of the algorithm
static GrB_Info adapter_CFL_init_outputs(void) {
    state.reachable = calloc(1, sizeof(GrB_Vector));
    return GrB_SUCCESS;
}

// run the algorithm
//
// this should be called after adapter_CFL_adv_init_outputs
static GrB_Info adapter_CFL_run(void) {
    // the graph size is derived from the adjacency matrices by the new signature
    TRY(LAGraph_CFL_reachability_RSM(state.reachable, state.adj_matrices, &state.rsm, state.sources, state.sources_num,
                                     state.batch_terminal_transitions, state.msg));

    return GrB_SUCCESS;
}

// check if the result of the algorithm is valid
//
// TODO: now check only count of reachibility pairs, make this more generic for other adapters
static ResultType adapter_CFL_is_result_valid(size_t valid_result) {
    (void)valid_result;
    return RESULT_UNKNOWN;
    // bool is_valid = false;
    // TRY(adapter_CFL_is_result_valid_common(state.outputs[0], valid_result, &is_valid));
    // return is_valid;
}

// TODO: now this is the same as adapter_CFL_adv_is_result_valid, make this more generic for other adapters
static size_t adapter_CFL_get_result(void) {
    GrB_Index result = 0;
    TRY(GrB_Vector_nvals(&result, *state.reachable));
    return result;
}

// free output matrices
//
// this should be called after each run of the algorithm
static GrB_Info adapter_CFL_free_outputs(void) {
    TRY(GrB_free(state.reachable));
    free(state.reachable);

    return GrB_SUCCESS;
}

// free all resources allocated by the adapter except outputs
//
// this should be called after all runs of the algorithm for the given config
static GrB_Info adapter_CFL_cleanup(void) {
    TRY(adapter_CFL_cleanup_common(&state.adj_matrices, state.rsm.terminal_count, (void **)NULL));
    free(state.sources);
    state.sources = NULL;
    state.sources_num = 0;

    return GrB_SUCCESS;
}

// free LAGraph\GraphBLAS resources
static GrB_Info adapter_CFL_teardown(void) {
    TRY(LAGraph_Finalize(state.msg));
    return GrB_SUCCESS;
}

// get the methods of the adapter
AdapterMethods adapter_CFL_CFPQ_RSM_get_methods(void) {
    AdapterMethods methods = {.setup = adapter_CFL_setup,
                              .teardown = adapter_CFL_teardown,
                              .init_outputs = adapter_CFL_init_outputs,
                              .free_outputs = adapter_CFL_free_outputs,
                              .run = adapter_CFL_run,
                              .prepare = adapter_CFL_prepare,
                              .cleanup = adapter_CFL_cleanup,
                              .is_result_valid = adapter_CFL_is_result_valid,
                              .get_result = adapter_CFL_get_result};
    return methods;
}
