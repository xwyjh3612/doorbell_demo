import fs from 'node:fs/promises';
import {setTimeout as delay} from 'node:timers/promises';

export async function writeReport(path, report, {
 writeFile=fs.writeFile,
 wait=delay
}={}) {
 const content=JSON.stringify(report,null,2);
 // Windows can deny replacing a report while the status page is reading it.
 // Write in place and retry sharing violations; readers retain their last
 // complete snapshot and retry after the short write completes.
 for(let attempt=0;;attempt++){
  try{
   await writeFile(path,content,'utf8');
   return;
  }catch(error){
   if(attempt>=49 || !['EPERM','EACCES','EBUSY'].includes(error.code))throw error;
   await wait(100);
  }
 }
}
