import json
from pathlib import Path
import generate_remote_terminal_placement as p

SOURCE_BLOBS={
    'remote_main_gnd_zone_candidate.kicad_pcb':'da5410d0280d546e8148e25f0bade7a6432d6a64',
    'remote_indicator_routing_candidate.kicad_pcb':'61582017d6837fbe895e65b1b32f67124f0d6cca',
    'vendor_XIAO_nRF54L15_v1.0.kicad_pcb':'e6da89e5ac5c150002c689307f5b5aeaf94eb546',
    'Diploma_Custom.kicad_sym':'ddf6e617c2a0346793f68b5dc600b979358e8228',
    'remote_pcb_partition_contract.json':'a8bd4ef4b682f4e7db4f2e4f719495d35084306d',
    '3dmodels/controllers/XIAO_nRF54L15_layout.json':'871e3fe59d667f634f2e252fe036e2a321f999a3',
    'Diploma_Electrical.pretty/GY_BMI160_12pin_candidate.kicad_mod':'f1943b9578f38e8a1a18549538a07fabf0f683cf',
    'Diploma_Electrical.pretty/GY_BMP280_6pin_candidate.kicad_mod':'c4a79a1b7de8241c64f271e2b506905f522752bc',
    'Diploma_Electrical.pretty/ZF24HP_2terminal_candidate.kicad_mod':'b63fc71acfd8eb3193ba0d73af048f77b2bcde86'}
NETS={'JX1':('REMOTE_LED_BLUE','REMOTE_LED_GREEN','REMOTE_LED_YELLOW','REMOTE_LED_RED','TCAx_SDA','TCAx_SCL','REMOTE_3V3','REMOTE_GND','REMOTE_5V','REMOTE_LOCAL_SCL','REMOTE_LOCAL_SDA','REMOTE_GND'), 'JG1':('REMOTE_3V3','REMOTE_GND','REMOTE_3V3','CANDIDATE_LOCAL_1_U18_SAO','REMOTE_LOCAL_SCL','REMOTE_LOCAL_SDA'), 'JB1':('REMOTE_3V3','REMOTE_GND','CANDIDATE_LOCAL_7_U120_CSB','CANDIDATE_LOCAL_8_U120_SDO','REMOTE_LOCAL_SCL','REMOTE_LOCAL_SDA'), 'JGE1':('GEO_P','GEO_N'), 'JL1':('REMOTE_LED_BLUE','REMOTE_LED_GREEN','REMOTE_LED_YELLOW','REMOTE_LED_RED','REMOTE_GND'), 'JL2':('REMOTE_LED_BLUE','REMOTE_LED_GREEN','REMOTE_LED_YELLOW','REMOTE_LED_RED','REMOTE_GND')}
# Back copper pads read from U9 in the pinned actual vendor PCB.
XIAO={'1':(7.62,-8.028,'P1.04/A0/D0'),'2':(5.08,-8.028,'P1.05/A1/D1'),'3':(2.54,-8.028,'P1.06/A2/D2'),'4':(0,-8.028,'P1.07/A3/D3'),'5':(-2.54,-8.028,'P1.10/D4/SDA'),'6':(-5.08,-8.028,'P1.11/D5/SCL'),'12':(2.54,8.028,'VSYS_3V3'),'13':(5.08,8.028,'GND'),'14':(7.62,8.028,'VBUS')}
AUX={'17':('TP13',107.13,77.88,1.6,'Net-(TP13-T)','R16','P0.03/D11/IMU_SCL'),'18':('TP14',104.5917,77.88,1.6,'Net-(TP14-T)','R17','P0.04/D12/IMU_SDA'),'26':('TP3',114.5,74.13,1.143,'GND',None,'GND')}
BMI={'3V3':(-5,-5.08),'GND':(-5,-2.54),'CS':(5,-2.54),'SAO':(5,5.08),'SCL':(5,0),'SDA':(5,2.54)}
BMP={'VCC':(6.35,-4),'GND':(3.81,-4),'CSB':(-3.81,-4),'SDO':(-6.35,-4),'SCL':(1.27,-4),'SDA':(-1.27,-4)}
GEO={'G+':(5,0),'G-':(-5,0)}


def xiao_world(x,y):return [-22.,round(20+x-108.4112,7),round(26.89-y+72.836,7)]


def destination(pin):
    ref=pin['targetRef'];num=pin['targetPin']
    if ref=='U301':
        if num in XIAO:
            x,y,net=XIAO[num];at=[108.3477+x,72.836+y]
            return {'ref':ref,'symbolPin':num,'sourcePad':'U9:'+num,'sourceNet':net,'sourcePcbAtMm':at,'padSizeMm':[1.626,1.725],'side':'B.Cu','nominalWorldCenterMm':xiao_world(*at),'outwardNormal':[-1,0,0],'evidence':'vendor_pcb_pad_nominal_transform','candidateRouteReady':False,'blocker':'Actual module revision, populated pad access and solder termination geometry not verified'}
        tp,x,y,d,net,link,signal=AUX[num]
        return {'ref':ref,'symbolPin':num,'sourcePad':tp+':1','sourceNet':net,'sourcePcbAtMm':[x,y],'padDiameterMm':d,'side':'B.Cu','nominalWorldCenterMm':xiao_world(x,y),'outwardNormal':[-1,0,0],'evidence':'vendor_pcb_testpoint_nominal_transform','candidateRouteReady':False,'signal':signal,'seriesLink':link,'seriesLinkValue':'0R' if link else None,'seriesLinkAttr':'smd dnp' if link else None,'blocker':'Source DNP series link; hardware continuity/population required' if link else 'Actual module revision and solder geometry not verified'}
    xy={'U18':BMI,'U120':BMP,'GEO1':GEO}[ref][num]
    return {'ref':ref,'symbolPin':num,'footprintLocalAtMm':list(xy),'nominalWorldCenterMm':None,'candidateRouteReady':False,'evidence':'provisional_project_footprint_only','blocker':'Actual module pad mapping, model registration, terminal height and solder/connector envelope unverified'}


def build():
    pins=p.pin_manifest();wires=[];seen=set()
    for pin in pins:
        ref=pin['ref'];num=pin['pin'];net=NETS[ref][num-1]
        if ref=='JL2':continue
        key=f'{ref}:{num}'
        if key in seen:raise ValueError('Duplicate start')
        seen.add(key)
        start={'ref':ref,'pin':num,'malePinRootMm':pin['origin'],'net':net}
        if ref=='JL1':
            end=next(x for x in pins if x['ref']=='JL2' and x['pin']==num)
            if net!=NETS['JL2'][num-1]:raise ValueError('Net mismatch')
            target={'ref':'JL2','pin':num,'malePinRootMm':end['origin'],'net':net,'evidence':'both_candidate_PCB_pad_nets_and_placement','candidateRouteReady':True}
            status='interboard_candidate_route_built'
        else:target=destination(pin);status='blocked_endpoint_qualification'
        wires.append({'id':key,'start':start,'destination':target,'status':status})
    if len(wires)!=31 or sum(w['destination']['ref']=='JL2' for w in wires)!=5:raise ValueError('Wire count')
    return {'schema':1,'stage':'5.5.17.4.5.2','status':'source_pinned_endpoint_contract_not_physical_qualification','sourceBlobsInspectedRemotely':SOURCE_BLOBS,'xiaoNominalTransform':'(-22,20+pcbX-108.4112,26.89-pcbY+72.836), back plane only','wires':wires,'socketEndings':36,'physicalWires':31,'interboardWires':5,'componentWires':26,'d11d12Resolution':{'status':'blocked_hardware_revision_and_population','procedure':['Identify exact board revision and Sense/non-Sense population','With power disconnected, verify continuity of R16/R17 and TP13/TP14 against the actual board schematic','If link absent, choose manufacturer-supported access or review hardware change separately; do not assume test points connected','Confirm pads and clearance before soldering or routing'],'noElectricalChanges':True},'limits':['Actual solder/termination contact centers are not certified; footprint-only coordinates cannot be used as world endpoints','D11/D12 links are DNP in pinned vendor source, not proven absent on purchased modules','All 31 wire identities captured; no component-side physical routes accepted']}

if __name__=='__main__':
    print(json.dumps(build(),indent=2))
