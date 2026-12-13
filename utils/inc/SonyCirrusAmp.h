#ifndef SONY_CIRRUS_AMP_H
#define SONY_CIRRUS_AMP_H

#ifdef SONYCIRRUS_AMP_EXT

#ifdef __cplusplus
extern "C" {
#endif

/* Khoi tao firmware DSP1 va nap hieu chuan TA 5V cho amp loa CS35L45 (L/R) */
void sony_cirrus_amp_init(int card);

/* Dung luong nen va giai phong tai nguyen cua SonyCirrusAmp */
void sony_cirrus_amp_deinit(void);

/* Kiem tra loi CSPL_ERRORNO cua amp L/R khi mo stream output */
int sony_cirrus_amp_check_fatal(void);

/* Xu ly key set parameter cua Cirrus speaker (khong ghi de TA) */
int sony_cirrus_amp_set_param(void *parms);

/* Xu ly key get parameter cua Cirrus speaker */
int sony_cirrus_amp_get_param(void *query, void *reply);

#ifdef __cplusplus
}
#endif

#endif /* SONYCIRRUS_AMP_EXT */

#endif /* SONY_CIRRUS_AMP_H */
