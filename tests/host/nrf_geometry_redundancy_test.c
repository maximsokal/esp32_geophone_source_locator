/* Distances in metres. Rotation preserves ranges, but lets both candidate
 * locations of G3 have the SAME barometric height in the solver frame. */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include "nrf_geometry_solver.h"
#include "nrf_geometry_triangles.h"

typedef struct { double x, y, z; } point_t;

static double range(point_t a, point_t b)
{
    return hypot(hypot(a.x-b.x,a.y-b.y),a.z-b.z);
}

static int32_t mm(double m)
{
    return (int32_t)lround(m*1000.0);
}

static double height(point_t p)
{
    const double slope = 2.5 - sqrt(3.0);
    return (p.y - slope*p.x) / hypot(1.0,slope);
}

static void solve(const point_t *points, unsigned count, bool biased, double scale, bool scale_z)
{
    nrf_geometry_node_input_t nodes[5];
    nrf_cs_pair_result_t pairs[10];
    size_t n = 0;
    for (unsigned i=0; i<count; ++i) {
        nodes[i] = (nrf_geometry_node_input_t){.node_id=i,.z_mm=mm(height(points[i])*(scale_z ? scale : 1))};
        for (unsigned j=i+1; j<count; ++j) {
            double d = range(points[i],points[j]);
            if (biased && i==0 && j==3) d = 2.5;
            pairs[n++] = (nrf_cs_pair_result_t){.node_a=i,.node_b=j,.state=NRF_CS_PAIR_VALID,
                .distance_mm=mm(d*scale),.spread_mm=33,.confidence=900,.valid_samples=18};
        }
    }
    assert(n==(count==4 ? 6U : 10U));
    nrf_geometry_triangle_report_t triangles;
    assert(nrf_geometry_triangles_check(pairs,n,&triangles));
    assert(triangles.inconsistent_count==0 && triangles.triangle_count==(count==4 ? 4U : 10U));
    nrf_geometry_solution_t s;
    assert(nrf_geometry_solver_solve_partial_with_anchor(nodes,count,pairs,n,0,&s)==NRF_GEOMETRY_OK);
    int sigma=0;
    for (unsigned i=0;i<count;++i) {
        assert(s.nodes[i].solved && s.nodes[i].node_id==i);
        if (s.nodes[i].uncertainty_mm>sigma) sigma=s.nodes[i].uncertainty_mm;
    }
    const nrf_geometry_node_position_t g=s.nodes[3];
    const double radius=hypot(hypot(g.x_mm,g.y_mm),g.z_mm);
    printf("nodes=%u biased=%d scale=%.2f scale_z=%d residual=%d inconsistent=%u sigma=%d solved03=%.2f\n",
           count,biased,scale,scale_z,s.max_residual_mm,(unsigned)s.inconsistent_pair_count,sigma,radius);
    fflush(stdout);
    if ((biased && count==5) || (scale!=1.0 && !scale_z)) {
        /* The residual distinguishes these cases from millimetre rounding.
         * It is not a guarantee of rejection by the device's tolerance. */
        assert(s.max_residual_mm>3);
    } else {
        assert(s.max_residual_mm<=3);
        assert(fabs(radius-(biased ? 2500.0 : 2000.0)*scale)<4.0);
    }
}

int main(void)
{
    /* One realization of the specified lengths. MAIN, G1 and G2 span y=0. */
    const point_t p[] = {{0,0,0},{1.125,0,1.8},{1.125,0,-1.8},{-1,sqrt(3.0),0},
                         {-0.24403709115774,2.94816,0.97447345399414}};
    const point_t fake = {0,2.5,0}, mirror = {0,-2.5,0};
    assert(mm(range(p[0],p[3]))==2000 && mm(range(p[0],fake))==2500);
    assert(fabs(height(fake)-height(p[3]))<1e-10);
    for (unsigned i=1;i<=2;++i) {
        assert(fabs(range(p[i],fake)-range(p[i],p[3]))<1e-10);
        assert(fabs(range(p[i],fake)-range(p[i],mirror))<1e-10);
    }
    assert(fabs(range(p[3],p[4])-sqrt(3.0))<1e-10);
    printf("G3-G4 true=%.6f alternative=%.6f reflected=%.6f m\n",
           range(p[3],p[4]),range(fake,p[4]),range(mirror,p[4]));
    assert(mm(range(p[3],p[4]))==1732 && mm(range(fake,p[4]))==1100 && mm(range(mirror,p[4]))==5540);
    solve(p,4,false,1,false);
    solve(p,4,true,1,false);
    solve(p,5,false,1,false);
    solve(p,5,true,1,false);
    solve(p,5,false,1.25,true);
    solve(p,5,false,1.25,false);
    return 0;
}
