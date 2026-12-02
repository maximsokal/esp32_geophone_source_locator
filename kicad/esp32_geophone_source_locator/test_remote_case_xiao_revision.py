import unittest
from pathlib import Path
import cadquery as cq
import generate_remote_case_xiao_revision as m
import generate_remote_xiao_service_revision as x
import generate_remote_integrated_sensor_wires as w

ROOT=Path(__file__).resolve().parent

class CaseRevisionTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.original=m.load(ROOT)
        cls.revised,cls.matches=m.replace(cls.original)

    def test_exact_original_and_local_hole_delta(self):
        before=self.original['case'][0];after=self.revised['case'][0]
        self.assertAlmostEqual(before.Volume(),after.Volume(),places=6)
        self.assertAlmostEqual(w.common(after,x.wall_hole(x.NEW_Y)),0.,places=6)
        self.assertAlmostEqual(w.common(after,x.wall_hole(x.OLD_Y)),x.wall_hole(x.OLD_Y).Volume(),places=6)
        self.assertAlmostEqual(w.common(before,after),before.Volume()-x.wall_hole(x.NEW_Y).Volume(),places=6)
        with self.assertRaises(ValueError):x.relocate_wall_hole(after)

    def test_only_one_body_replaced_in_each_hardware_group(self):
        for k,i in self.matches.items():
            self.assertEqual(len(self.revised[k]),18)
            self.assertIsNot(self.original[k][i],self.revised[k][i])
            for j in range(18):
                if i!=j:self.assertIs(self.original[k][j],self.revised[k][j])
        self.assertAlmostEqual(x.seat_area(self.revised['bracket'][self.matches['bracket']]),.96,places=6)

    def test_missing_model_group_fails_closed(self):
        original=dict(self.original);del original['screw']
        with self.assertRaises(ValueError):m.replace(original)

    def test_preview_changes_only_expected_paths(self):
        for name,sha,_,count,placements in m.PREVIEWS:
            p=ROOT/name;self.assertEqual(w.git_blob(p),sha);text=p.read_text();new=m.preview_text(text,count)
            for k,(model,_) in m.SOURCE.items():
                self.assertEqual(new.count(m.NAMES[k]+'.step'),count)
                new=new.replace(m.NAMES[k]+'.step',model+'.step')
            self.assertEqual(new,text)
            with self.assertRaises(ValueError):m.preview_text(text,count+1)

    def test_native_revision_against_preview(self):
        report=m.screen(ROOT,self.original,self.revised,self.matches)
        self.assertEqual(report['status'],'local_revision_screen_pass_not_release')
        self.assertFalse(report['positiveVolumeHits']);self.assertFalse(report['externalDriverHits'])
        self.assertEqual(report['sourcePreviewPlacements'],54)
        self.assertGreaterEqual(min(report['shortToolClearancesToRevisedMountMm'].values()),.1)

if __name__=='__main__':unittest.main()
