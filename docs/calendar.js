// Shared by the browser and unattended Studio pulls via QuickJS.
function calendarPlan({date, width:w, height:h, accent, holidays, title, target}) {
  const [year, month, today] = date.split("-").map(Number);
  const first = new Date(Date.UTC(year, month-1, 1)).getUTCDay();
  const count = new Date(Date.UTC(year, month, 0)).getUTCDate();
  const rows = Math.max(5, Math.ceil((count + first) / 7));
  const portrait = w < h;
  const red = "#c42e21", black = "#1f192b", white = "#ffffff";
  const bg = ({red, blue:"#1945aa", green:"#36673f", yellow:"#f0d307", black})[accent] || red;
  const fg = accent === "yellow" ? black : white;
  const commands = [];
  const box = (x,y,width,height,color) => commands.push(["box",x,y,width,height,color]);
  const label = (x,y,size,color,text,maxWidth,align="center") =>
    commands.push(["text",x,y,size,color,String(text),maxWidth,align]);
  const days = [], events = [];
  for (let day=1; day<=count; day++) {
    const lunar = Solar.fromYmd(year, month, day).getLunar();
    const lm = lunar.getMonthInChinese().replace("闰","閏").replace("腊","臘") + "月";
    const ld = lunar.getDayInChinese();
    const key = date.slice(0,7).replace("-","") + String(day).padStart(2,"0");
    const name = holidays[key];
    if (name) events.push({day,name});
    days.push({day, lunar:lunar.getDay() === 1 ? lm : ld, full:lm+ld, name});
  }
  const header = portrait ? 98 : 70;
  box(0,0,w,h,white);
  box(0,0,w,header,bg);
  const months = "January February March April May June July August September October November December".split(" ");
  const weekdays = "Sunday Monday Tuesday Wednesday Thursday Friday Saturday".split(" ");
  label(20,portrait?31:22,portrait?30:25,fg,months[month-1]+" "+year,w-132,"left");
  label(20,portrait?70:50,portrait?20:18,fg,
        weekdays[(first+today-1)%7]+"   農曆 "+days[today-1].full,w-124,"left");
  label(w-20,header/2,portrait?65:48,fg,today,90,"right");

  const footer = title ? (portrait ? 55 : 40) : 6;
  const eventLines = Math.ceil(events.length / 2);
  const keyHeight = eventLines ? eventLines*(portrait?26:22)+14 : 0;
  const top = header+(portrait?44:32);
  const bottom = h-footer-keyHeight-5;
  const rowH = (bottom-top)/rows, colW = (w-16)/7;
  ["日","一","二","三","四","五","六"].forEach((wd,i) =>
    label(8+(i+.5)*colW,(header+top)/2,portrait?19:16,i===0||i===6?red:black,wd,colW));
  for (const d of days) {
    const index = first+d.day-1, col = index%7;
    const x = 8+(col+.5)*colW, y = top+(Math.floor(index/7)+.5)*rowH;
    const selected = d.day===today;
    const color = d.name||col===0||col===6 ? red : black;
    if (selected) box(Math.round(x-colW/2)+3,Math.round(y-rowH/2)+2,
                      Math.floor(colW)-6,Math.floor(rowH)-4,bg);
    const size = Math.min(portrait?26:22,Math.floor(rowH*.45));
    const small = Math.min(portrait?17:15,Math.floor(rowH*.34));
    label(x,y-small*.6,size,selected?fg:color,d.day,colW-14);
    label(x,y+size*.59,small,selected?fg:(d.name?red:black),d.lunar,colW-8);
    if (d.name) box(Math.round(x+size*.63),Math.round(y-small*.6-size*.42),6,6,selected?fg:red);
  }
  if (events.length) box(14,bottom+4,w-28,2,red);
  events.forEach(({day,name},i) => {
    const x = 16+(i%2)*(w-16)/2;
    const y = bottom+10+(Math.floor(i/2)+.5)*(portrait?26:22);
    label(x,y,portrait?17:16,red,day+"  "+name,w/2-24,"left");
  });
  if (title) {
    const diff = Math.round((Date.parse(target)-Date.parse(date))/86400000);
    const suffix = !Number.isFinite(diff) ? "" : diff===0 ? " · Today" :
      " · "+Math.abs(diff)+(Math.abs(diff)===1?" day":" days")+(diff>0?" left":" ago");
    box(12,h-footer+2,w-24,footer-10,"#f0d307");
    label(w/2,h-footer/2-2,portrait?20:17,black,title+suffix,w-46);
  }
  return {commands,events,days};
}
