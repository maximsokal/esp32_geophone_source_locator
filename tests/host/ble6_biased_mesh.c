/* A reciprocal bias is invisible to direction agreement. All lengths in mm. */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "nrf_geometry_solver.h"
#include "nrf_geometry_triangles.h"
#include "ui_workflow_model.h"

static void run(int bias)
{
    const nrf_cs_policy_t policy = {.pair_timeout_ms=2400, .max_attempts=2, .samples_per_pair=9,
        .min_confidence=500, .full_rotation=true, .require_both_directions=true};
    const nrf_cs_node_id_t ids[] = {0,1,2,3};
    const nrf_geometry_node_input_t nodes[] = {{.node_id = 0, .z_mm = 0}, {.node_id = 1, .z_mm = 0}, {.node_id = 2, .z_mm = 0},
        {.node_id = 3, .z_mm = 1200}};
    /* (0,0,0), (3000,0,0), (0,4000,0), (3000,4000,1200). */
    const int truth[4][4] = {{0,3000,4000,5142},{3000,0,5000,4176},
                             {4000,5000,0,3231},{5142,4176,3231,0}};
    nrf_cs_scheduler_t scheduler;
    assert(nrf_cs_scheduler_init(&scheduler,&policy)==NRF_CS_OK);
    assert(nrf_cs_scheduler_start_cycle(&scheduler,ids,4)==NRF_CS_OK);
    for (int i=0; i<108; ++i) {
        nrf_cs_step_t step;
        assert(nrf_cs_scheduler_next_step(&scheduler,&step)==NRF_CS_STEP_READY);
        int a=step.initiator, b=step.reflector;
        assert(a>=0 && a<4 && b>=0 && b<4 && a!=b);
        int extra = ((a==0 && b==3) || (a==3 && b==0)) ? bias : 0;
        nrf_cs_measurement_t m={.outcome=NRF_CS_OUTCOME_SUCCESS,.confidence=900,
                                .distance_mm=truth[a][b]+extra};
        assert(nrf_cs_scheduler_complete_step(&scheduler,&step,&m)==NRF_CS_OK);
    }
    assert(nrf_cs_scheduler_pair_count(&scheduler)==6);
    nrf_cs_pair_result_t *p=scheduler.pairs;
    nrf_geometry_triangle_report_t triangles;
    assert(nrf_geometry_triangles_check(p,6,&triangles));
    assert(triangles.triangle_count==4 && triangles.inconsistent_count==0);
    nrf_geometry_solution_t s;
    assert(nrf_geometry_solver_solve(nodes,4,p,6,&s)==NRF_GEOMETRY_OK);
    printf("bias=%d residual=%d inconsistent=%u\n",bias,s.max_residual_mm,(unsigned)s.inconsistent_pair_count);
    assert(s.node_count==4 && nrf_geometry_metrics_consistent(s.inconsistent_pair_count,s.max_residual_mm));
    ui_workflow_ranging_t r={.available=true,.pairs_done=6,.pairs_total=6,.pair_count=6,
        .node_count=4,.residual_valid=true,.residual_mm=s.max_residual_mm};
    for (int i=0;i<6;++i) {
        assert(p[i].state==NRF_CS_PAIR_VALID && p[i].valid_samples==18 && !p[i].single_direction);
        assert(p[i].direction_disagreement_mm==0);
        r.pairs[i].node_a=p[i].node_a;
        r.pairs[i].node_b=p[i].node_b;
        r.pairs[i].valid=true;
        r.pairs[i].distance_mm=p[i].distance_mm;
        printf("pair %d %d %d %d %d\n",p[i].node_a,p[i].node_b,p[i].distance_mm,p[i].spread_mm,p[i].confidence);
    }
    for (int i=0;i<4;++i) {
        nrf_geometry_node_position_t n=s.nodes[i];
        assert(n.solved && n.node_id==i && nrf_geometry_position_uncertainty_acceptable(n.uncertainty_mm));
        printf("node %d %d %d %d %d %d\n",i,n.x_mm,n.y_mm,n.z_mm,n.residual_mm,n.uncertainty_mm);
        r.sigma_mm[i]=n.uncertainty_mm;
    }
    const double length=hypot(hypot(s.nodes[3].x_mm,s.nodes[3].y_mm),s.nodes[3].z_mm);
    printf("solved03=%.3f\n",length);
    assert(bias ? length>5142+400 : fabs(length-5142)<3);
    workflow_snapshot_t snap={.step=WORKFLOW_STEP_RANGING_RESULT,
        .allowed_actions=WORKFLOW_ACTION(WORKFLOW_COMMAND_CONFIRM)};
    ui_workflow_model_state_t state={0};
    ui_workflow_model_t model;
    ui_workflow_model_build(&snap,&r,&state,100U,&model);
    assert(model.lines[0].key==UI_I18N_KEY_TFT_WORKFLOW_RANGING_SUCCESS);
    printf("TFT key=%u\n",(unsigned)model.lines[0].key);
}

int main(void)
{
    run(0);
    run(600);
    return 0;
}
