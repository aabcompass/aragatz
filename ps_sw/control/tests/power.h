/* Included by model.c. Simulate the echo platform dispatcher, open-drain
 * interrupt and MCP23S08 pin directions separately from output latches. */
static void (*dispatch_irq)(void *);
static int irq_enabled, drop_enable, irq_test;
static unsigned pulses[9], responds=0x1ff, ok_mask=0x1ff, missing_low;
static unsigned caps, power_frames;
static uint8_t pins[3];

void XScuGic_RegisterHandler(uint32_t base, int id, void (*handler)(void *), void *ref)
{
    assert(base==0xf8f00100 && id==61 && !ref && !dispatch_irq);
    dispatch_irq=handler;
}
void XScuGic_SetPriTrigTypeByDistAddr(uint32_t dist,uint32_t id,uint8_t pri,uint8_t trig)
{
    assert(dist==0xf8f01000 && id==61 && pri==0xa8 && trig==1);
}
void XScuGic_EnableIntr(uint32_t dist,uint32_t id)
{
    assert(dist==0xf8f01000 && id==61 && dispatch_irq);
    irq_enabled=1;
}
void XScuGic_DisableIntr(uint32_t dist,uint32_t id)
{
    assert(dist==0xf8f01000 && id==61);
    irq_enabled=0;
}
void XScuGic_WriteReg(uint32_t dist,uint32_t reg,uint32_t value)
{
    assert(irq_enabled && dist==0xf8f01000 && reg==0x204 && value==(1U<<29));
    if (strcmp(scenario(),"power_noirq")) dispatch_irq(NULL);
}

static void power_frame(void)
{
    unsigned word=hk[4], opcode=word>>16, a=(word>>8)&255, v=word&255;
    assert((hk[2]&1) && opcode>=0x40 && opcode<=0x45 && a<=10);
    unsigned c=(opcode-0x40)/2;
    uint8_t *r=mcp[c];
    ++power_frames;
    if (opcode&1) {
        power_data=r[a];
        if (a==9) power_data=(pins[c]&r[0])|(r[10]&~r[0]);
        if (a==8) ++caps;
        if (a==8 || a==9) {
            r[7]=0;
            hk[3]=!(mcp[0][7]|mcp[1][7]|mcp[2][7]);
        }
        return;
    }
    assert(a==0 || a==2 || a==3 || a==4 || a==10);
    if (irq_test) {
        assert(c==2 && (a==2 || a==3 || a==4) && (v==0 || v==2));
        if (a==2 && v) {
            assert(irq_enabled && r[0]==0x2a && r[3]==2 && r[4]==2 && !r[10]);
            r[7]=2;
            r[8]=pins[c];
            hk[3]=0;
            if (strcmp(scenario(),"power_test_missed")) dispatch_irq(NULL);
        }
        if (a==3 && v==0 && !strcmp(scenario(),"power_test_restore")) return;
    }
    if (a==2 && drop_enable && v) return;
    if (a==10 && !v && missing_low) return;
    if (a==0) assert((v&0x2a)==0x2a);
    if (a==10) assert(!(v&~0x15));
    unsigned old=r[10]&~r[0];
    r[a]=v;
    for (unsigned j=0;j<3;++j) {
        unsigned b=1U<<(2*j), k=c*3+j;
        if (!(r[0]&b)) {
            if (r[10]&b) {
                if (!(old&b)) ++pulses[k];
                assert((ARAGATZ_HVPS_EC_MASK>>k)&1U);
                assert(!(r[2]&(3*b)) && (cath[0]&0x3ffff)==0x3ffff);
            } else pins[c]&=~(3*b);
        } else if (old&b) {
            if ((responds>>k)&1U) pins[c]|=b;
            if (((responds&ok_mask)>>k)&1U) pins[c]|=2*b;
        }
    }
}

static void raise_lines(unsigned c,unsigned bits)
{
    assert(irq_enabled && !(bits&~mcp[c][2]));
    pins[c]&=~bits;
    mcp[c][7]=bits;
    mcp[c][8]=pins[c];
    hk[3]=0;
    unsigned old=power_frames;
    dispatch_irq(NULL);
    assert(!irq_enabled && old==power_frames);
    transfer_data();
}

static void step_ms(unsigned delay)
{
    ticks+=delay*1000;
    transfer_data();
}

static void finish_power(void)
{
    for (unsigned i=0;i<2000 && hvps_busy();++i) step_ms(1);
    assert(!hvps_busy());
}

static void check_power(void)
{
    const char *test=scenario();
    char out[RESPONSE_SIZE];
    unsigned all=ARAGATZ_HVPS_EC_MASK;
    assert(dispatch_irq && !irq_enabled);
    cath[6]=cath[12]=0;
    cmd("hvps 7 on","ERR HVPS_NEED_ALL_DAC");
    if (all==0x1c0) {
        cmd("hvps 1,7 on","ERR HVPS_NOT_CONNECTED");
        cmd("hvps 1 off","ERR HVPS_NOT_CONNECTED");
    }
    dac_model=1;
    cmd("hvps all configure dac 0,1,2,3,4,5,6,7,8","OK accepted=1 id=1");
    finish_hvps();
    assert(started==3 && !cath_writes);
    dac_model=0;
    power_model=1;
    for (unsigned c=0;c<3;c++) {
        mcp[c][0]=0x2a;
        mcp[c][5]=0x3c;
    }
    if (!strncmp(test,"power_test_",11)) {
        irq_test=1;
        pins[2]=2;
        cmd("diag hvps irq","ERR HVPS_NOT_OFF");
        pins[2]=0;
        GREG(GEN_STATUS)=1;
        cmd("diag hvps irq","ERR BUSY");
        GREG(GEN_STATUS)=0;
        if (!strcmp(test,"power_test_missed")) {
            cmd("diag hvps irq","ERR HVPS_IRQ_MISSED");
            cmd("hvps 7 on","ERR HVPS_IRQ_REQUIRED");
        } else if (!strcmp(test,"power_test_restore")) {
            cmd("diag hvps irq","ERR HVPS_IRQ_RESTORE");
            cached_status("hvps 7 status",out);
            assert(strstr(out,"fault=HVPS_IRQ_RESTORE") && !strstr(out,"unconfirmed=0x000"));
            assert(reboot_check());
        } else {
            cmd("diag hvps irq","OK irq=pass irq_id=61 exp=3 ec=7 intf=0x02 intcap=0x00 restored=1");
            char info[]="info";
            command(info,out);
            assert(strstr(out,"hvps_irq_count=1 hvps_irq_chain=pass"));
        }
        assert(!irq_enabled && !cath_writes && !mcp[2][2] && !mcp[2][4] && !mcp[2][10]);
        assert(hk[3] && mcp[2][0]==0x2a && caps==1);
        if (strcmp(test,"power_test_restore")) assert(!mcp[2][3]);
        return;
    }
    if (!strcmp(test,"power_noirq")) {
        cmd("hvps 7 on","ERR HVPS_IRQ_REQUIRED");
        assert(!cath_writes && !power_frames);
        cmd("hvps all off","OK accepted=1 id=2");
        finish_power();
        cmd("hvps all config","OK id=2 result=off");
        return;
    }
#if ARAGATZ_BOOT_WDT
    cmd("hvps 7 on","ERR HVPS_WDT_REQUIRED");
    boot_wdt_confirm();
#endif
    if (!strcmp(test,"power_code1")) ok_mask &= ~(1U<<6);
    if (!strcmp(test,"power_nolatch")) responds &= ~(1U<<6);
    if (!strcmp(test,"power_partial")) responds &= ~(1U<<8);
    if (!strcmp(test,"power_failed")) drop_enable=1;
    int group=!strcmp(test,"power_group");
    cmd(group ? "hvps all on" : "hvps 9,7 on","OK accepted=1 id=2");
    cmd("hvps 7 on","ERR BUSY");
    if (!strcmp(test,"power_cancel")) {
        for (int i=0;i<50 && !pulses[6];++i) step_ms(1);
        assert(pulses[6]==1);
        cmd("hvps 9 off","OK accepted=1 id=3");
        finish_power();
        step_ms(1000);
        cmd("hvps all config","OK id=3 result=off");
        assert(!mcp[2][10] && mcp[2][0]==0x2a && !pulses[8]);
        return;
    }
    finish_power();
    cached_status("hvps all config",out);
    assert(strstr(out,"dac_known=1 cathode_known=1") && strstr(out,"ec7_dac=6 ec8_dac=7 ec9_dac=8"));
    assert((cath[0]&0x3ffff)==0x3ffff && !(cath[1]&1) && !(cath[2]&1));
    if (!strcmp(test,"power_partial")) {
        assert(strstr(out,"result=failed") && strstr(out,"HVPS_NO_HVON"));
        assert(pulses[6]==1 && pulses[8]==10 && !mcp[2][2] && !mcp[2][10]);
        cached_status("hvps all status",out);
        assert(strstr(out,"active=0x000") && strstr(out,"ec7=off") && strstr(out,"ec9=off"));
        return;
    }
    if (drop_enable || !strcmp(test,"power_nolatch")) {
        assert(strstr(out,"result=failed") && !mcp[2][2] && !mcp[2][10]);
        assert(strstr(out,drop_enable ? "HVPS_EXP_READBACK" : "HVPS_NO_HVON"));
        assert(pulses[6]==(drop_enable ? 1U : 10U) && !pulses[8]);
        cmd("hvps 7 on","ERR HVPS_OFF_REQUIRED");
        return;
    }
    assert(strstr(out,"result=on") && irq_enabled);
    assert(mcp[2][2]==(group ? 0x3f : (ok_mask==0x1ff ? 0x33 : 0x31)));
    assert(mcp[2][3]==mcp[2][2] && mcp[2][4]==mcp[2][2]);
    for (unsigned k=0;k<9;k++) assert(pulses[k]==(((group ? all : 0x140)>>k)&1));
    cmd("hvps 7 on","ERR HVPS_ALREADY_ON");
    cmd("hvps all configure dac 0","ERR HVPS_ACTIVE");
    cmd("diag hvps gpio","ERR HVPS_ACTIVE");
    cmd("diag hvps irq","ERR HVPS_ACTIVE");
    assert(!strcmp(reboot_check(),"HVPS_ACTIVE"));
    cached_status("hvps 9,7 status",out);
    assert(strstr(out,"ec9=on_ok") && strstr(out,"ec9_protection=hvon_hvok"));
    if (!strcmp(test,"power_code1")) {
        assert(strstr(out,"ec7=on_not_ok") && strstr(out,"ec7_protection=hvon_only"));
        pins[2]|=2;
        step_ms(51);
        cached_status("hvps 7 status",out);
        assert(strstr(out,"ec7=on_ok") && strstr(out,"ec7_protection=hvon_only") && mcp[2][2]==0x31);
    }
    if (!strcmp(test,"power_irq") || !strcmp(test,"power_trip")) {
        raise_lines(2,3);
        cached_status("hvps 7 status",out);
        assert(caps==1 && mcp[2][2]==0x30 && strstr(out,"pending=0x03000"));
        assert(strstr(out,"ec7_hvon_events=1 ec7_hvok_events=1"));
        if (!strcmp(test,"power_trip")) {
            for (int i=0;i<100;i++) step_ms(5);
            assert(mcp[2][0]==0x3b);
            step_ms(5);
            step_ms(21);
            cached_status("hvps all status",out);
            assert(strstr(out,"pending=0x00000 tripped=0x040") && strstr(out,"fault=HVPS_LINE_LOW"));
            assert(strstr(out,"ec7=off") && strstr(out,"ec9=on_ok") && mcp[2][2]==0x30);
        } else {
            pins[2]|=3;
            step_ms(3);
            assert(mcp[2][2]==0x30);
            step_ms(2);
            assert(mcp[2][2]==0x33);
        }
    }
    if (!strcmp(test,"power_limit")) {
        for (int i=0;i<1001;i++) {
            raise_lines(2,2);
            if (i<1000) pins[2]|=2;
            step_ms(5);
        }
        step_ms(21);
        cached_status("hvps all status",out);
        assert(strstr(out,"ec7_hvok_events=1001") && strstr(out,"fault=HVPS_IRQ_LIMIT"));
        assert(mcp[2][2]==0x30);
    }
    if (!strcmp(test,"power_extend")) {
        unsigned writes=cath_writes;
        cmd("hvps 8 on","OK accepted=1 id=3");
        finish_power();
        assert(cath_writes==writes && mcp[2][2]==0x3f && pulses[7]==1);
        cmd("hvps 7 off","OK accepted=1 id=4");
        finish_power();
        assert(mcp[2][2]==0x3c && mcp[2][0]==0x3e && mcp[2][10]==0x14);
        cmd("hvps all off","OK accepted=1 id=5");
        finish_power();
        assert(!mcp[2][2] && !mcp[2][10]);
        return;
    }
    if (group && all==0x1ff) {
        raise_lines(0,3);
        for (int i=0;i<100;i++) step_ms(5);
        ticks+=5000;
        raise_lines(1,2);
        assert(mcp[0][2]==0x3c && mcp[1][2]==0x3d && mcp[2][2]==0x3f);
        pins[1]|=2;
        step_ms(21);
        assert(mcp[1][2]==0x3f);
        cached_status("hvps all status",out);
        assert(strstr(out,"ec1=off") && strstr(out,"ec4=on_ok") && strstr(out,"ec9=on_ok"));
        assert(strstr(out,"tripped=0x001") && strstr(out,"unconfirmed=0x000"));
    }
    if (!strcmp(test,"power_capture")) GREG(GEN_STATUS)=1;
    if (!strcmp(test,"power_missing_irq")) {
        /* The GIC missed a persistent low. The periodic GPIO audit sees it. */
        pins[2]&=~2U;
        step_ms(51);
        assert(mcp[2][2]==0x31);
        pins[2]|=2;
        step_ms(6);
        assert(mcp[2][2]==0x33);
    }
    if (!strcmp(test,"power_manual")) {
        cath[1]|=1;
        step_ms(51);
        cached_status("hvps all status",out);
        assert(strstr(out,"fault=HVPS_ADCV_ACTIVE") && !strstr(out,"unconfirmed=0x000"));
        assert(!mcp[2][10] && mcp[2][0]==0x2a);
    }
    if (!strcmp(test,"power_drift")) {
        mcp[2][2]=0;
        step_ms(51);
        cached_status("hvps all status",out);
        assert(strstr(out,"fault=HVPS_EXP_READBACK") && !strstr(out,"unconfirmed=0x000"));
    }
    if (!strcmp(test,"power_verify")) missing_low=1;
    if (!strcmp(test,"power_timeout")) stuck_frame=1;
    cmd("hvps all off","OK accepted=1 id=3");
    finish_power();
    if (missing_low || stuck_frame) {
        cmd("hvps all config","OK id=3 result=failed");
        cached_status("hvps all status",out);
        assert(strstr(out,"valid=0") && !strstr(out,"unconfirmed=0x000"));
        assert(reboot_check());
    } else {
        cmd("hvps all config","OK id=3 result=off");
        assert(!irq_enabled && !mcp[2][2] && !mcp[2][10] && mcp[2][0]==0x2a);
        cached_status("hvps all status",out);
        assert(strstr(out,"ec7=off") && strstr(out,"ec9=off") && strstr(out,"unconfirmed=0x000"));
    }
    printf("PASS: %s GPIO and protection\n",test);
}
