"""A fixed capability contract shared by every model-quality scenario."""
def slot(description, values=None, required=True, kind='string', **constraints):
    value={'type':kind,'description':description,'required':required}
    if values is not None: value['enum']=values
    if constraints: value['schema']=constraints
    return value


def build(root):
    def call(step,service,op,intent,devices=()):
        value={'step_id':step,'service':service,'request_timeout_ms':120000,'request':{'operation':op,'intent':intent,
            'slots':{'from':'context.intent.slots'},'resume_from':{'from':'context.resume','default':None}}}
        if devices: value['devices']=list(devices)
        return value
    def group(intent,description,slots,steps,mode='insert',resume='after_step'):
        for previous,current in zip(steps,steps[1:]):
            current['depends_on']=previous['step_id']
        return {'step_id':intent,'name':description,'description':description,'on_intent':[intent],
            'slots':slots,'transition':{'mode':mode,'after_success':'resume','after_failure':'hold'},
            'resume':{'mode':resume},'steps':steps}
    location=['lobby','meeting_room','warehouse','charging_station','exhibition']
    groups=[
      group('drink','给访客制作并递送饮品，需要饮品种类和配送位置',{
        'beverage':slot('饮品种类',['water','coffee','juice']),
        'destination':slot('递送位置',location),
        'count':slot('杯数',required=False,kind='integer',minimum=1,maximum=3)},[
        call('plan','planner','plan','drink'),call('deliver','arm','manipulate','drink',['mock.arm'])]),
      group('navigate','带机器人移动到指定位置',{'destination':slot('导航目的地',location)},[
        call('plan','planner','plan','navigate'),call('drive','base','drive','navigate',['mock.base'])],mode='replace',resume='checkpoint'),
      group('company_intro','介绍公司的产品、业务与技术',{},[
        call('explain','dialogue','introduce','company_intro')],resume='checkpoint'),
      group('tour','引导访客前往展厅并讲解，先移动后介绍',{},[
        call('drive','base','drive','tour',['mock.base']),call('explain','dialogue','explain','tour')]),
      group('inspect','到指定区域巡检并生成检测报告',{
        'zone':slot('巡检区域',['lobby','warehouse','exhibition'])},[
        call('drive','base','drive','inspect',['mock.base']),
        call('scan','planner','scan','inspect'),call('report','dialogue','report','inspect')],mode='enqueue'),
      group('deliver_package','搬运包裹到目的地',{'destination':slot('包裹目的地',location)},[
        call('pick','arm','manipulate','deliver_package',['mock.arm']),
        call('drive','base','drive','deliver_package',['mock.base']),
        call('place','arm','manipulate','deliver_package',['mock.arm'])],mode='enqueue'),
      group('charge','机器人前往充电站充电',{},[call('drive','base','drive','charge',['mock.base'])],mode='replace'),
      group('visitor_route','完整接待：介绍公司、带到展厅、返回大厅',{},[
        call('intro','dialogue','introduce','visitor_route'),
        call('guide','base','drive','visitor_route',['mock.base']),
        call('exhibit','dialogue','explain','visitor_route'),
        call('return_lobby','base','drive','visitor_route',['mock.base'])]),
      group('assist','回答访客业务问题',{'question':slot('访客问题')},[
        call('answer','dialogue','answer','assist')]),
      group('goodbye','访客明确要求结束整个接待会话',{},[call('farewell','dialogue','farewell','goodbye')],mode='replace')]
    return {'id':'real_model_robot_reception','name':'接待、配送、导航、巡检与充电综合 Mock 任务',
      'event_sources':{'speech':{'kind':'event','binding':'mock.asr.final','type':'speech.final'}},
      'arbitration':{'primitive':'R2R.Core.ConversationalArbiter','params':{'profile':'evaluation'},
        'event_sources':['speech'],'timeout_ms':65000,'on_error':'hold',
        'interaction':{'service':'speech_output','timeout_ms':3000}},
      'arbitration_limits':{'pending_events':64,'queued_activities':16,'paused_depth':8,
        'stop_timeout_ms':1000,'session_timeout_ms':600000},
      'finish_when':{'intent':'goodbye'},
      'services':{name:{'primitive':'R2R.Test.RobotCapability','params':{'root':str(root)}}
        for name in ['planner','arm','base','dialogue','speech_output']},'steps':groups}
