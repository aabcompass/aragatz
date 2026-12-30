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
        unsigned line=irq_test==2 ? 8 : 2;
        assert(c==(irq_test==2 ? 1U : 2U) && (a==2 || a==3 || a==4) && (v==0 || v==line));
        if (a==2 && v) {
            assert(irq_enabled && r[0]==0x2a && r[3]==line && r[4]==line && !r[10]);
            r[7]=line;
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
                assert((hvps_ec_mask()>>k)&1U);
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

static void check_wiring(void)
{
    char out[RESPONSE_SIZE];
    unsigned writes=hv_writes;
    cmd("hvps all on","ERR HVPS_EC_REQUIRED");
    cmd("diag hvps irq","ERR HVPS_EC_REQUIRED");
    cmd("diag hvps gpio","ERR HVPS_EC_REQUIRED");
    cmd("hvps all configure dac 0","ERR HVPS_EC_REQUIRED");
    cmd("hvps 1,1 init","ERR HVPS_EC");
    cmd("hvps 0 init","ERR HVPS_EC");
    cmd("hvps 7 init extra","ERR SYNTAX");
    cached_status("hvps all status",out);
    assert(strstr(out,"error=HVPS_EC_REQUIRED hvps_ec_mask=0x000 ec1=unknown"));
    GREG(GEN_STATUS)=1;
    cmd("hvps all init","ERR BUSY");
    GREG(GEN_STATUS)=0;
    assert(!hvps_ec_mask());
    cmd("hvps 9,5 init","OK hvps_ec_mask=0x110");
    assert(hv_writes==writes && !started);
    power_model=1;
    for (unsigned c=0;c<3;c++) { mcp[c][0]=0x2a; mcp[c][5]=0x3c; }
    pins[2]=3; /* EC7 is floating, not the selected test input. */
    irq_test=2;
    cmd("diag hvps irq","OK irq=pass irq_id=61 exp=2 ec=5 intf=0x08 intcap=0x00 restored=1");
    irq_test=0;
    cmd("hvps 7 on","ERR HVPS_NOT_CONNECTED");
    cmd("hvps all off","OK accepted=1 id=1");
    finish_power();
    cmd("hvps 5,9 init","OK hvps_ec_mask=0x110");
    cached_status("hvps all status",out);
    assert(strstr(out,"valid=1") && strstr(out,"ec5=off") && strstr(out,"ec7=not_connected"));
    char info[]="info";
    command(info,out);
    assert(strstr(out,"hvps_irq_chain=pass"));
    writes=hv_writes;
    cmd("hvps 7,8,9 init","OK hvps_ec_mask=0x1c0");
    command(info,out);
    assert(strstr(out,"hvps_irq_chain=untested"));
    cached_status("hvps all status",out);
    assert(strstr(out,"valid=0") && strstr(out,"ec5=not_connected") && strstr(out,"ec7=unknown"));
    cmd("hvps all init","OK hvps_ec_mask=0x1ff");
    assert(hv_writes==writes);
}

/* Start with EC7 and EC9 under protection. Check the real scheduler,
 * shared SPI selector and exact 24-bit words, not only the job report. */
static void check_live(const char *test)
{
    char out[RESPONSE_SIZE];
    dac_model=1;
    cath_writes=0;
    const char *change="hvps 9,7 configure dac 2501,2500 cathode 2,0";
    GREG(GEN_STATUS)=1;
    cmd(change,"ERR BUSY");
    GREG(GEN_STATUS)=0;
    channels[0].used=1;
    cmd(change,"ERR BUSY");
    channels[0].used=0;
    cmd("hvps 7 configure cathode 4","ERR HVPS_CATHODE");
    assert(!live_frames && !cath_writes);
    if (!strcmp(test,"power_live_cath")) {
        cmd("hvps all configure cathode 0,1,2,3,0,1,2,3,1","OK accepted=1 id=3");
        transfer_data();
        assert(hvps_busy() && cath_writes==3 && (cath[0]&0x3ffff)==0x1e4e4);
        /* A protection audit before CHECK_CATHODE must use the new word. */
        step_ms(51);
        assert(!hvps_busy() && irq_enabled && !live_frames);
        cmd("hvps all config","OK id=3 result=written frames=0 dac_known=1 cathode_known=1 error=none");
        cmd("hvps 8 on","ERR HVPS_CATHODE_CHANGED");
        assert(!pulses[7]);
        cath[0]^=1;
        step_ms(51);
        cached_status("hvps all status",out);
        assert(strstr(out,"fault=HVPS_CATHODE_CHANGED") && !strstr(out,"unconfirmed=0x000"));
        assert(!mcp[2][10] && !irq_enabled);
        cmd("hvps all init","ERR HVPS_ACTIVE");
    } else if (!strcmp(test,"power_live_dac")) {
        cmd("hvps all configure dac 2500","OK accepted=1 id=3");
        finish_power();
        assert(live_frames==3 && !cath_writes && irq_enabled);
        for (unsigned i=0;i<3;i++) for (unsigned j=0;j<3;j++)
            assert(live_dac[i][j]==(((0x30U|1U<<i)<<16)|0x9c40U));
        cmd("hvps 7 config","OK id=3 result=sent frames=3 dac_known=1 cathode_known=1 error=none ec7_dac=2500 ec7_cathode=3");
    } else if (!strcmp(test,"power_live_fail")) {
        cath_fail=2; /* The TRANSMIT bit never rose. */
        cmd("hvps 7 configure cathode 1","OK accepted=1 id=3");
        finish_power();
        cmd("hvps 7 config","OK id=3 result=failed frames=0 dac_known=1 cathode_known=0 error=HVPS_CATHODE_TRANSMIT");
        cached_status("hvps all status",out);
        assert(strstr(out,"valid=0") && strstr(out,"fault=HVPS_CATHODE_TRANSMIT"));
        assert(!mcp[2][10] && !irq_enabled);
    } else {
        cmd(change,"OK accepted=1 id=3");
        cmd("hvps 9 init","ERR BUSY");
        transfer_data();
        assert(live_frames==1 && !cath_writes && irq_enabled);
        if (!strcmp(test,"power_live_cancel")) {
            cmd("hvps all off","OK accepted=1 id=4");
            finish_power();
            step_ms(1000);
            assert(live_frames==1 && !cath_writes && !mcp[2][10] && !irq_enabled);
            cmd("hvps 7 config","OK id=4 result=off frames=0 dac_known=0 cathode_known=0");
            return;
        }
        raise_lines(2,2);
        assert(caps==1 && live_frames==1 && mcp[2][2]==0x31);
        if (!strcmp(test,"power_live_trip")) {
            for (int i=0;i<101;++i) step_ms(5);
            step_ms(21);
            assert(!hvps_busy() && live_frames==1 && !cath_writes);
            cmd("hvps 7 config","OK id=3 result=failed frames=1");
            cached_status("hvps all status",out);
            assert(strstr(out,"fault=HVPS_LINE_LOW") && strstr(out,"active=0x100"));
            cmd(change,"ERR HVPS_OFF_REQUIRED");
        } else {
            pins[2]|=2;
            step_ms(3);
            assert(live_frames==1);
            step_ms(2);
            assert(live_frames==2 && mcp[2][2]==0x33);
            finish_power();
            step_ms(51);
            static const uint32_t expected[][3]={
                {0x310000,0x310030,0x319c40}, {0x320010,0x320040,0x320070},
                {0x340020,0x340050,0x349c50}
            };
            assert(live_frames==3 && !memcmp(live_dac,expected,sizeof expected));
            assert(cath_writes==3 && (cath[0]&0x3ffff)==0x2cfff && !(cath[2]&1));
            cached_status("hvps all config",out);
            assert(strstr(out,"id=3 result=written frames=3") && strstr(out,"ec7_dac=2500 ec8_dac=7 ec9_dac=2501"));
            assert(strstr(out,"ec7_cathode=0 ec8_cathode=3 ec9_cathode=2"));
            cached_status("hvps all status",out);
            assert(strstr(out,"active=0x140 pending=0x00000") && strstr(out,"fault=none"));
            assert(strstr(out,"ec7_hvok_events=1") && mcp[2][2]==0x33 && irq_enabled);
            assert(pulses[6]==1 && pulses[8]==1 && !pulses[7]);
        }
    }
    cmd("hvps all off","OK accepted=1 id=4");
    finish_power();
    cmd("hvps 7 config","OK id=4 result=off");
    assert(!irq_enabled && !mcp[2][10] && !mcp[2][2]);
}

static void check_power(void)
{
    const char *test=scenario();
    char out[RESPONSE_SIZE];
    unsigned all=hvps_ec_mask();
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
        cmd("hvps 7,8,9 init","OK hvps_ec_mask=0x1c0");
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
            cmd("hvps 8,9 init","OK hvps_ec_mask=0x180");
            cmd("hvps 8 on","ERR HVPS_IRQ_REQUIRED");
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
    cmd("hvps 7 init","ERR BUSY");
    cmd("hvps 7 configure cathode 0","ERR BUSY");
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
    cmd("hvps 7 init","ERR HVPS_ACTIVE");
    assert(hvps_ec_mask()==all);
    cmd("diag hvps gpio","ERR HVPS_ACTIVE");
    cmd("diag hvps irq","ERR HVPS_ACTIVE");
    assert(!strcmp(reboot_check(),"HVPS_ACTIVE"));
    cached_status("hvps 9,7 status",out);
    assert(strstr(out,"ec9=on_ok") && strstr(out,"ec9_protection=hvon_hvok"));
    if (!strncmp(test,"power_live_",11)) { check_live(test); return; }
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
